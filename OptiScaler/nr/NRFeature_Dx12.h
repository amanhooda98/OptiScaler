#pragma once

#include <d3d12.h>
#include <filesystem>
#include <string>
#include <cstdint>

struct NVSDK_NGX_Parameter;

namespace OptiNR
{
enum class Status
{
    NotInitialized,
    Ready,
    Refused,
    Failed
};

struct EvalInput
{
    ID3D12GraphicsCommandList* commandList = nullptr;
    ID3D12Resource* color = nullptr;
    ID3D12Resource* motionVectors = nullptr;
    ID3D12Resource* depth = nullptr;
    ID3D12Resource* output = nullptr;     // display-res upscaled image
    ID3D12Resource* backbuffer = nullptr; // usually same as output for post-pass
    std::uint32_t renderWidth = 0;
    std::uint32_t renderHeight = 0;
    std::uint32_t displayWidth = 0;
    std::uint32_t displayHeight = 0;
    float mvScaleX = 1.0f;
    float mvScaleY = 1.0f;
    bool reset = false;
    bool depthInverted = false;
    float intensity = 1.0f;
};

bool EnsureInitialized(ID3D12Device* device, const EvalInput& input);
bool Evaluate(const EvalInput& input);
void Shutdown();
Status GetStatus();
const std::string& GetStatusText();
std::filesystem::path RuntimePath();
} // namespace OptiNR
