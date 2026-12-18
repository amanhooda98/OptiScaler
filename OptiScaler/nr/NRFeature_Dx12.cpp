#include "pch.h"
#include "NRFeature_Dx12.h"

#include "pascal/NeuralAdmission.h"
#include "pascal/NeuralRuntimeKernels.h"
#include "pascal/NeuralLaunchHook.h"
#include "pascal/NeuralLaunchSubmission.h"

#include "Config.h"
#include "Logger.h"
#include "State.h"
#include "Util.h"

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>

#include <Windows.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <filesystem>
#include <format>
#include <mutex>

using Microsoft::WRL::ComPtr;

namespace OptiNR
{
namespace
{
constexpr unsigned long long kGenericCmsId = 0x0876232Cull;
constexpr auto kFeatureApiVersion = static_cast<NVSDK_NGX_Version>(0x15);
constexpr const char* kProjectId = "f1b2e5d8-9c4a-4e7b-8a36-5d2e90c47a11";
constexpr const char* kEngineVersion = "optiscaler-nr-pascal";
constexpr auto kFeature = static_cast<NVSDK_NGX_Feature>(0x12);

using PFN_InitProject = NVSDK_NGX_Result(NVSDK_CONV*)(const char*, NVSDK_NGX_EngineType, const char*, const wchar_t*,
                                                      ID3D12Device*, const NVSDK_NGX_FeatureCommonInfo*,
                                                      NVSDK_NGX_Version);
using PFN_InitExt = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version,
                                                  const NVSDK_NGX_FeatureCommonInfo*);
using PFN_Shutdown = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12Device*);
using PFN_GetCapabilityParameters = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
using PFN_DestroyParameters = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);
using PFN_AllocateParameters = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
using PFN_CreateFeature = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature,
                                                        NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using PFN_EvaluateFeature = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*,
                                                          NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback);
using PFN_ReleaseFeature = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);

struct State
{
    std::mutex mutex;
    Status status = Status::NotInitialized;
    std::string statusText = "NR not initialized";
    HMODULE module = nullptr;
    bool ownsModule = false;
    bool publicInit = false;
    bool directInit = false;
    ID3D12Device* device = nullptr;
    std::uint32_t displayWidth = 0;
    std::uint32_t displayHeight = 0;
    std::uint32_t renderWidth = 0;
    std::uint32_t renderHeight = 0;

    PFN_InitProject initProject = nullptr;
    PFN_InitExt initExt = nullptr;
    PFN_Shutdown shutdown = nullptr;
    PFN_GetCapabilityParameters getCap = nullptr;
    PFN_DestroyParameters destroyParams = nullptr;
    PFN_AllocateParameters allocParams = nullptr;
    PFN_CreateFeature createFeature = nullptr;
    PFN_EvaluateFeature evaluateFeature = nullptr;
    PFN_ReleaseFeature releaseFeature = nullptr;

    NVSDK_NGX_Parameter* params = nullptr;
    NVSDK_NGX_Handle* feature = nullptr;
};

State g;

std::filesystem::path DllDir()
{
    try
    {
        auto dll = Util::DllPath().parent_path();
        if (!dll.empty())
            return dll;
    }
    catch (...)
    {
    }
    return std::filesystem::current_path();
}

bool IsUsable(NVSDK_NGX_Result r) { return NVSDK_NGX_SUCCEED(r) || r == NVSDK_NGX_Result_FAIL_FeatureAlreadyExists; }

void SetStatus(Status s, std::string text)
{
    g.status = s;
    g.statusText = std::move(text);
    if (s == Status::Ready)
        LOG_INFO("[NR] {}", g.statusText);
    else if (s == Status::Refused)
        LOG_WARN("[NR] {}", g.statusText);
    else if (s == Status::Failed)
        LOG_ERROR("[NR] {}", g.statusText);
    else
        LOG_DEBUG("[NR] {}", g.statusText);
}

template <class T> T Sym(HMODULE m, const char* name) { return reinterpret_cast<T>(GetProcAddress(m, name)); }

LUID AdapterLuid(ID3D12Device* device)
{
    LUID luid {};
    if (!device)
        return luid;
    const auto luidValue = device->GetAdapterLuid();
    std::memcpy(&luid, &luidValue, sizeof(luid));
    return luid;
}

void ReleaseFeatureLocked()
{
    if (g.feature && g.releaseFeature)
    {
        g.releaseFeature(g.feature);
        g.feature = nullptr;
    }
    if (g.params)
    {
        if (g.destroyParams)
            g.destroyParams(g.params);
        g.params = nullptr;
    }
}

void ShutdownLocked()
{
    ReleaseFeatureLocked();
    if (g.device)
    {
        if (g.directInit && g.shutdown)
            g.shutdown(g.device);
        // public NGX init is process-wide in some games; do not shutdown here.
    }
    if (g.module && g.ownsModule)
    {
        FreeLibrary(g.module);
    }
    g.module = nullptr;
    g.ownsModule = false;
    g.publicInit = false;
    g.directInit = false;
    g.device = nullptr;
    g.displayWidth = g.displayHeight = g.renderWidth = g.renderHeight = 0;
    g.initProject = nullptr;
    g.initExt = nullptr;
    g.shutdown = nullptr;
    g.getCap = nullptr;
    g.destroyParams = nullptr;
    g.allocParams = nullptr;
    g.createFeature = nullptr;
    g.evaluateFeature = nullptr;
    g.releaseFeature = nullptr;
    g.status = Status::NotInitialized;
    g.statusText = "NR not initialized";
}
} // namespace

std::filesystem::path RuntimePath()
{
    auto cfg = Config::Instance()->NrDllPath.has_value() ? Config::Instance()->NrDllPath.value() : std::wstring(L"");
    if (!cfg.empty())
    {
        std::filesystem::path p(cfg);
        if (p.is_relative())
            p = DllDir() / p;
        return p;
    }
    return DllDir() / L"HelixSR-NR" / L"nvngx_dlssnr.dll";
}

static std::filesystem::path PackPath(const std::filesystem::path& runtime)
{
    auto cfg = Config::Instance()->NrPackPath.has_value() ? Config::Instance()->NrPackPath.value() : std::wstring(L"");
    if (!cfg.empty())
    {
        std::filesystem::path p(cfg);
        if (p.is_relative())
            p = DllDir() / p;
        return p;
    }
    return runtime.parent_path() / L"nvngx_dlssnr_310.9.16_pascal_v1.trpk";
}

Status GetStatus()
{
    std::scoped_lock lock(g.mutex);
    return g.status;
}
const std::string& GetStatusText()
{
    static std::string empty;
    std::scoped_lock lock(g.mutex);
    return g.statusText;
}

void Shutdown()
{
    std::scoped_lock lock(g.mutex);
    ShutdownLocked();
}

bool EnsureInitialized(ID3D12Device* device, const EvalInput& input)
{
    std::scoped_lock lock(g.mutex);
    if (!Config::Instance()->NrEnabled.value_or_default())
    {
        SetStatus(Status::Refused, "disabled by config");
        return false;
    }

    if (g.status == Status::Ready && g.feature && g.device == device && g.displayWidth == input.displayWidth &&
        g.displayHeight == input.displayHeight && g.renderWidth == input.renderWidth &&
        g.renderHeight == input.renderHeight)
        return true;

    if (g.status == Status::Ready && g.device == device &&
        (g.displayWidth != input.displayWidth || g.displayHeight != input.displayHeight ||
         g.renderWidth != input.renderWidth || g.renderHeight != input.renderHeight))
    {
        LOG_INFO("[NR] size changed {}x{}->{}x{} (render {}x{}->{}x{}), recreating feature", g.renderWidth,
                 g.renderHeight, input.renderWidth, input.renderHeight, g.displayWidth, g.displayHeight,
                 input.displayWidth, input.displayHeight);
        ReleaseFeatureLocked();
        g.status = Status::NotInitialized;
    }

    if (g.status == Status::Failed || g.status == Status::Refused)
        return false;

    if (g.module && g.device != device)
        ShutdownLocked();

    const auto runtime = RuntimePath();
    const auto pack = PackPath(runtime);
    if (!std::filesystem::exists(runtime))
    {
        SetStatus(Status::Refused, std::format("runtime not found: {}", runtime.string()));
        return false;
    }
    if (!std::filesystem::exists(pack))
    {
        SetStatus(Status::Refused, std::format("pack not found: {}", pack.string()));
        return false;
    }

    const auto luid = AdapterLuid(device);
    auto cap = TheosRenderPipeline::NeuralRendering::QueryNeuralAdmission(luid, runtime, input.renderWidth,
                                                                          input.renderHeight, 1, true, false, 0, true);
    if (cap.Refusal())
    {
        SetStatus(Status::Refused, cap.Refusal());
        return false;
    }

    if (!g.module)
    {
        g.module = LoadLibraryExW(runtime.c_str(), nullptr,
                                  LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        g.ownsModule = g.module != nullptr;
        if (!g.module)
        {
            SetStatus(Status::Failed, std::format("LoadLibrary failed ({})", GetLastError()));
            return false;
        }

        const auto kernelResult =
            TheosRenderPipeline::NeuralRendering::ApplyRuntimeKernels(g.module, pack, true, false);
        LOG_INFO("[NR] ApplyRuntimeKernels applied={} unsafe={} status={}", kernelResult.applied, kernelResult.unsafe,
                 kernelResult.status);
        if (!kernelResult.applied)
        {
            SetStatus(kernelResult.unsafe ? Status::Failed : Status::Refused, kernelResult.status);
            if (g.ownsModule)
                FreeLibrary(g.module);
            g.module = nullptr;
            g.ownsModule = false;
            return false;
        }

        std::string hookReason;
        if (!TheosRenderPipeline::NeuralRendering::InstallLaunchHook(
                g.module, TheosRenderPipeline::NeuralRendering::RuntimeLaunchRequirements(g.module),
                cap.architecture ? cap.architecture : 61, hookReason))
        {
            SetStatus(Status::Refused, hookReason.empty() ? "launch hook install failed" : hookReason);
            if (g.ownsModule)
                FreeLibrary(g.module);
            g.module = nullptr;
            g.ownsModule = false;
            return false;
        }

        g.initProject = Sym<PFN_InitProject>(g.module, "NVSDK_NGX_D3D12_Init_with_ProjectID");
        g.initExt = Sym<PFN_InitExt>(g.module, "NVSDK_NGX_D3D12_Init_Ext");
        g.shutdown = Sym<PFN_Shutdown>(g.module, "NVSDK_NGX_D3D12_Shutdown1");
        g.getCap = Sym<PFN_GetCapabilityParameters>(g.module, "NVSDK_NGX_D3D12_GetCapabilityParameters");
        g.destroyParams = Sym<PFN_DestroyParameters>(g.module, "NVSDK_NGX_D3D12_DestroyParameters");
        g.allocParams = Sym<PFN_AllocateParameters>(g.module, "NVSDK_NGX_D3D12_AllocateParameters");
        g.createFeature = Sym<PFN_CreateFeature>(g.module, "NVSDK_NGX_D3D12_CreateFeature");
        auto evalC = Sym<PFN_EvaluateFeature>(g.module, "NVSDK_NGX_D3D12_EvaluateFeature_C");
        auto eval = Sym<PFN_EvaluateFeature>(g.module, "NVSDK_NGX_D3D12_EvaluateFeature");
        g.evaluateFeature = evalC ? evalC : eval;
        g.releaseFeature = Sym<PFN_ReleaseFeature>(g.module, "NVSDK_NGX_D3D12_ReleaseFeature");
        if (!g.createFeature || !g.evaluateFeature || !g.releaseFeature || (!g.getCap && !g.allocParams))
        {
            SetStatus(Status::Failed, "NR runtime exports missing");
            ShutdownLocked();
            return false;
        }
    }

    if (!g.publicInit && !g.directInit)
    {
        NVSDK_NGX_FeatureCommonInfo common {};
        auto dataPath = DllDir().wstring();
        const wchar_t* paths[] = { dataPath.c_str() };
        common.PathListInfo.Path = paths;
        common.PathListInfo.Length = 1;

        auto initResult = NVSDK_NGX_Result_Fail;
        if (g.initProject)
            initResult = g.initProject(kProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, kEngineVersion, dataPath.c_str(),
                                       device, &common, kFeatureApiVersion);
        if (IsUsable(initResult))
        {
            g.publicInit = true;
            LOG_INFO("[NR] public NGX init ok (0x{:X})", (unsigned) initResult);
        }
        else
        {
            LOG_WARN("[NR] public NGX init failed (0x{:X}), trying direct path", (unsigned) initResult);
            if (g.initExt)
            {
                auto ext = g.initExt(kGenericCmsId, dataPath.c_str(), device, kFeatureApiVersion, &common);
                if (IsUsable(ext))
                {
                    g.directInit = true;
                    LOG_INFO("[NR] direct NGX init ok (0x{:X})", (unsigned) ext);
                }
                else
                    LOG_WARN("[NR] direct NGX init failed (0x{:X})", (unsigned) ext);
            }
            if (!g.directInit)
            {
                SetStatus(Status::Failed, std::format("NGX init failed (0x{:X})", (unsigned) initResult));
                return false;
            }
        }
        g.device = device;
    }

    if (!g.params)
    {
        NVSDK_NGX_Result r = NVSDK_NGX_Result_Fail;
        if (g.getCap)
            r = g.getCap(&g.params);
        if ((!g.params || NVSDK_NGX_FAILED(r)) && g.allocParams)
            r = g.allocParams(&g.params);
        if (!g.params || NVSDK_NGX_FAILED(r))
        {
            SetStatus(Status::Failed, std::format("NGX params failed (0x{:X})", (unsigned) r));
            return false;
        }
    }

    if (!g.feature)
    {
        g.params->Set(NVSDK_NGX_Parameter_Width, input.renderWidth);
        g.params->Set(NVSDK_NGX_Parameter_Height, input.renderHeight);
        g.params->Set(NVSDK_NGX_Parameter_OutWidth, input.displayWidth);
        g.params->Set(NVSDK_NGX_Parameter_OutHeight, input.displayHeight);
        g.params->Set(NVSDK_NGX_Parameter_PerfQualityValue, 0);
        g.params->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, 0);
        g.params->Set("DLSSNR.Width", (unsigned) input.displayWidth);
        g.params->Set("DLSSNR.Height", (unsigned) input.displayHeight);
        g.params->Set("DLSSNR.Hint.Render.Preset", 1);
        g.params->Set("DLSSNR.ScalingRatio",
                      input.displayWidth > 0 ? (float) input.renderWidth / (float) input.displayWidth : 1.0f);
        g.params->Set("CreationNodeMask", 1u);
        g.params->Set("VisibilityNodeMask", 1u);

        auto createResult = g.createFeature(input.commandList, kFeature, g.params, &g.feature);
        if (NVSDK_NGX_FAILED(createResult) || !g.feature)
        {
            SetStatus(Status::Failed, std::format("CreateFeature failed (0x{:X})", (unsigned) createResult));
            return false;
        }

        g.displayWidth = input.displayWidth;
        g.displayHeight = input.displayHeight;
        g.renderWidth = input.renderWidth;
        g.renderHeight = input.renderHeight;
        SetStatus(Status::Ready, std::format("ready {}x{} -> {}x{}", input.renderWidth, input.renderHeight,
                                             input.displayWidth, input.displayHeight));
    }

    return g.status == Status::Ready;
}

static void SetU(NVSDK_NGX_Parameter* p, const char* name, unsigned v) { p->Set(name, (unsigned int) v); }

bool Evaluate(const EvalInput& input)
{
    std::scoped_lock lock(g.mutex);
    if (g.status != Status::Ready || !g.feature || !g.evaluateFeature || !g.params)
        return false;
    if (!input.commandList || !input.color || !input.motionVectors || !input.depth || !input.output)
        return false;

    std::string hookReason;
    if (!TheosRenderPipeline::NeuralRendering::LaunchHookReady(g.module, hookReason))
    {
        SetStatus(Status::Failed, hookReason.empty() ? "launch hook not ready" : hookReason);
        return false;
    }
    if (!TheosRenderPipeline::NeuralRendering::LaunchHookHealthy(g.module, hookReason))
    {
        SetStatus(Status::Failed, hookReason.empty() ? "launch hook unhealthy" : hookReason);
        return false;
    }

    auto* p = g.params;
    p->Set("DLSSNR.Color", input.color);
    p->Set("DLSSNR.MVec", input.motionVectors);
    p->Set("DLSSNR.Depth", input.depth);
    p->Set("DLSSNR.Output", input.output);
    p->Set("DLSSNR.Backbuffer", input.backbuffer ? input.backbuffer : input.output);
    p->Set("DLSSNR.ControlMask", (ID3D12Resource*) nullptr);
    p->Set("DLSSNR.UI", (ID3D12Resource*) nullptr);
    p->Set("DLSSNR.UIAlpha", (ID3D12Resource*) nullptr);
    p->Set("DLSSNR.BidirectionalDistortionField", (ID3D12Resource*) nullptr);

    auto setRect = [&](const char* base, unsigned w, unsigned h)
    {
        std::string b(base);
        SetU(p, (b + "SubrectBaseX").c_str(), 0);
        SetU(p, (b + "SubrectBaseY").c_str(), 0);
        SetU(p, (b + "SubrectWidth").c_str(), w);
        SetU(p, (b + "SubrectHeight").c_str(), h);
    };
    setRect("DLSSNR.Color", input.renderWidth, input.renderHeight);
    setRect("DLSSNR.MVec", input.renderWidth, input.renderHeight);
    setRect("DLSSNR.Depth", input.renderWidth, input.renderHeight);
    setRect("DLSSNR.Output", input.displayWidth, input.displayHeight);
    setRect("DLSSNR.Backbuffer", input.displayWidth, input.displayHeight);
    setRect("DLSSNR.ControlMask", 0, 0);
    setRect("DLSSNR.UI", 0, 0);
    setRect("DLSSNR.UIAlpha", 0, 0);
    setRect("DLSSNR.BidirectionalDistortionField", 0, 0);

    p->Set("DLSSNR.MVecScaleX", input.mvScaleX);
    p->Set("DLSSNR.MVecScaleY", input.mvScaleY);
    p->Set("DLSSNR.Reset", input.reset ? 1u : 0u);
    p->Set("DLSSNR.DepthInverted", input.depthInverted ? 1u : 0u);
    p->Set("DLSSNR.Enabled", 1u);
    p->Set("DLSSNR.Intensity", Config::Instance()->NrIntensity.value_or(input.intensity));
    p->Set("DLSSNR.LocalToneStrength", 1.0f);
    p->Set("DLSSNR.LocalStructureStrength", 1.0f);
    p->Set("DLSSNR.SkinStructureStrength", 1.0f);
    p->Set("DLSSNR.UseAutoMask", 1u);
    p->Set("DLSSNR.Style", 0u);
    p->Set("DLSSNR.UICorrection", 0u);
    p->Set("DLSS.Indicator.Invert.X.Axis", 0u);
    p->Set("DLSS.Indicator.Invert.Y.Axis", 0u);

    auto r = g.evaluateFeature(input.commandList, g.feature, p, nullptr);
    if (NVSDK_NGX_FAILED(r))
    {
        // fail closed but keep session for debugging; don't crash
        LOG_ERROR("[NR] EvaluateFeature failed (0x{:X})", (unsigned) r);
        SetStatus(Status::Failed, std::format("EvaluateFeature failed (0x{:X})", (unsigned) r));
        return false;
    }

    return true;
}
} // namespace OptiNR
