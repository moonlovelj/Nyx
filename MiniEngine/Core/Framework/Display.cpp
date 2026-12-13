//
// Copyright (c) Microsoft. All rights reserved.
// This code is licensed under the MIT License (MIT).
// THIS CODE IS PROVIDED *AS IS* WITHOUT WARRANTY OF
// ANY KIND, EITHER EXPRESS OR IMPLIED, INCLUDING ANY
// IMPLIED WARRANTIES OF FITNESS FOR A PARTICULAR
// PURPOSE, MERCHANTABILITY, OR NON-INFRINGEMENT.
//
// Developed by Minigraph
//
// Author:  James Stanard 
//

#include "pch.h"
#include "Display.h"
#include "GpuMemory.h"
#include "GraphicsCore.h"
#include "BufferManager.h"
#include "ColorBuffer.h"
#include "SystemTime.h"
#include "CommandContext.h"
#include "RootSignature.h"
#include "ImageScaling.h"
#include "PostEffects.h"
#include "Reconstruction.h"
#include "TemporalEffects.h"
#include <algorithm>

#pragma comment(lib, "dxgi.lib") 

// This macro determines whether to detect if there is an HDR display and enable HDR10 output.
// Currently, with HDR display enabled, the pixel magnfication functionality is broken.
#define CONDITIONALLY_ENABLE_HDR_OUTPUT 1

namespace GameCore { extern HWND g_hWnd; }

#include "CompiledShaders/ScreenQuadPresentVS.h"
#include "CompiledShaders/BufferCopyPS.h"
#include "CompiledShaders/PresentSDRPS.h"
#include "CompiledShaders/PresentHDRPS.h"
#include "CompiledShaders/CompositeSDRPS.h"
#include "CompiledShaders/ScaleAndCompositeSDRPS.h"
#include "CompiledShaders/CompositeHDRPS.h"
#include "CompiledShaders/BlendUIHDRPS.h"
#include "CompiledShaders/ScaleAndCompositeHDRPS.h"
#include "CompiledShaders/MagnifyPixelsPS.h"
#include "CompiledShaders/GenerateMipsLinearCS.h"
#include "CompiledShaders/GenerateMipsLinearOddCS.h"
#include "CompiledShaders/GenerateMipsLinearOddXCS.h"
#include "CompiledShaders/GenerateMipsLinearOddYCS.h"
#include "CompiledShaders/GenerateMipsGammaCS.h"
#include "CompiledShaders/GenerateMipsGammaOddCS.h"
#include "CompiledShaders/GenerateMipsGammaOddXCS.h"
#include "CompiledShaders/GenerateMipsGammaOddYCS.h"

#define SWAP_CHAIN_BUFFER_COUNT 3

DXGI_FORMAT SwapChainFormat = DXGI_FORMAT_R10G10B10A2_UNORM;

using namespace Math;
using namespace ImageScaling;
using namespace Graphics;

namespace
{
    FrameResolution s_FrameResolution = {};
    PixelSize s_PostEffectsSize = {};
    PixelSize s_RequestedOutputSize = {1920, 1080};
    float s_FrameTime = 0.0f;
    uint64_t s_FrameIndex = 0;
    int64_t s_FrameStartTick = 0;

    BoolVar s_EnableVSync("Timing/VSync", true);
    BoolVar s_LimitTo30Hz("Timing/Limit To 30Hz", false);
    BoolVar s_DropRandomFrames("Timing/Drop Random Frames", false);

    MONITORINFO GetWindowMonitorInfo()
    {
        const HMONITOR monitor = GameCore::g_hWnd != nullptr
            ? MonitorFromWindow(GameCore::g_hWnd, MONITOR_DEFAULTTONEAREST)
            : MonitorFromPoint(POINT{}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO info = {};
        info.cbSize = sizeof(info);
        if (!GetMonitorInfoW(monitor, &info))
        {
            info.rcMonitor = {0, 0, static_cast<LONG>(g_DisplayWidth), static_cast<LONG>(g_DisplayHeight)};
            info.rcWork = info.rcMonitor;
        }
        return info;
    }
}

namespace Graphics
{
    void PreparePresentSDR(ColorBuffer& frameColor);
    void PreparePresentHDR(ColorBuffer& frameColor);
    void CompositeOverlays( GraphicsContext& Context );

    enum eResolution { k720p, k900p, k1080p, k1440p, k1800p, k2160p, kMonitorNative, kResolutionCount };
    enum eEQAAQuality { kEQAA1x1, kEQAA1x8, kEQAA1x16 };

    const uint32_t kNumPredefinedResolutions = kResolutionCount;

    char MonitorResolutionLabel[64] = "Monitor Native";
    const char* ResolutionLabels[] = { "1280x720", "1600x900", "1920x1080", "2560x1440", "3200x1800", "3840x2160", MonitorResolutionLabel };
#ifdef _GAMING_DESKTOP
    // This can set the window size to common dimensions.  It's also possible for the window to take on other dimensions
    // through resizing or going full-screen.
    EnumVar DisplayResolution("Graphics/Display/Display Resolution", kMonitorNative, kNumPredefinedResolutions, ResolutionLabels);
#endif

    bool g_bEnableHDROutput = false;
    NumVar g_HDRPaperWhite("Graphics/Display/Paper White (nits)", 250.0f, 100.0f, 500.0f, 50.0f);
    NumVar g_MaxDisplayLuminance("Graphics/Display/Peak Brightness (nits)", 1000.0f, 250.0f, 10000.0f, 50.0f);
    const char* HDRModeLabels[] = { "HDR", "SDR", "Side-by-Side" };
    EnumVar HDRDebugMode("Graphics/Display/HDR Debug Mode", 0, 3, HDRModeLabels);

    uint32_t g_DisplayWidth = 1920;
    uint32_t g_DisplayHeight = 1080;
    ColorBuffer g_PreDisplayBuffer;

    void ResolutionToUINT(eResolution res, uint32_t& width, uint32_t& height)
    {
        switch (res)
        {
        case kMonitorNative:
        {
            const MONITORINFO monitorInfo = GetWindowMonitorInfo();
            width = static_cast<uint32_t>(monitorInfo.rcMonitor.right - monitorInfo.rcMonitor.left);
            height = static_cast<uint32_t>(monitorInfo.rcMonitor.bottom - monitorInfo.rcMonitor.top);
            sprintf_s(MonitorResolutionLabel, "Monitor Native (%ux%u)", width, height);
            break;
        }
        default:
        case k720p:
            width = 1280;
            height = 720;
            break;
        case k900p:
            width = 1600;
            height = 900;
            break;
        case k1080p:
            width = 1920;
            height = 1080;
            break;
        case k1440p:
            width = 2560;
            height = 1440;
            break;
        case k1800p:
            width = 3200;
            height = 1800;
            break;
        case k2160p:
            width = 3840;
            height = 2160;
            break;
        }
    }

    void SetDisplayResolution(void)
    {
#ifdef _GAMING_DESKTOP
        static int SelectedDisplayRes = -1;
        uint32_t width, height;
        ResolutionToUINT(eResolution((int)DisplayResolution), width, height);
        const bool monitorModeChanged = DisplayResolution == kMonitorNative &&
            (s_RequestedOutputSize != PixelSize{width, height});
        if (SelectedDisplayRes == DisplayResolution && !monitorModeChanged)
            return;

        SelectedDisplayRes = DisplayResolution;
        Display::ConfigureWindow();
#endif
    }

    ColorBuffer g_DisplayPlane[SWAP_CHAIN_BUFFER_COUNT];
    UINT g_CurrentBuffer = 0;

    IDXGISwapChain1* s_SwapChain1 = nullptr;

    RootSignature s_PresentRS;
    GraphicsPSO s_BlendUIPSO(L"Core: BlendUI");
    GraphicsPSO s_BlendUIHDRPSO(L"Core: BlendUIHDR");
    GraphicsPSO PresentSDRPS(L"Core: PresentSDR");
    GraphicsPSO PresentHDRPS(L"Core: PresentHDR");
    GraphicsPSO CompositeSDRPS(L"Core: CompositeSDR");
    GraphicsPSO ScaleAndCompositeSDRPS(L"Core: ScaleAndCompositeSDR");
    GraphicsPSO CompositeHDRPS(L"Core: CompositeHDR");
    GraphicsPSO ScaleAndCompositeHDRPS(L"Core: ScaleAndCompositeHDR");
    GraphicsPSO MagnifyPixelsPS(L"Core: MagnifyPixels");

    const char* FilterLabels[] = { "Bilinear", "Sharpening", "Bicubic", "Lanczos" };
    EnumVar UpsampleFilter("Graphics/Display/Scaling Filter", kSharpening, kFilterCount, FilterLabels);

    enum DebugZoomLevel { kDebugZoomOff, kDebugZoom2x, kDebugZoom4x, kDebugZoom8x, kDebugZoom16x, kDebugZoomCount };
    const char* DebugZoomLabels[] = { "Off", "2x Zoom", "4x Zoom", "8x Zoom", "16x Zoom" };
    EnumVar DebugZoom("Graphics/Display/Magnify Pixels", kDebugZoomOff, kDebugZoomCount, DebugZoomLabels);
}

void Display::ConfigureWindow(void)
{
#ifdef _GAMING_DESKTOP
    uint32_t width, height;
    ResolutionToUINT(eResolution((int)DisplayResolution), width, height);
    const MONITORINFO monitorInfo = GetWindowMonitorInfo();
    const bool monitorNative = DisplayResolution == kMonitorNative;

    LONG_PTR style = GetWindowLongPtrW(GameCore::g_hWnd, GWL_STYLE);
    style &= ~(static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW) | WS_POPUP);
    style |= monitorNative ? WS_POPUP : WS_OVERLAPPEDWINDOW;
    SetWindowLongPtrW(GameCore::g_hWnd, GWL_STYLE, style);

    RECT windowRect = monitorInfo.rcMonitor;
    if (!monitorNative)
    {
        windowRect = {0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        AdjustWindowRectExForDpi(&windowRect, static_cast<DWORD>(style), FALSE,
            static_cast<DWORD>(GetWindowLongPtrW(GameCore::g_hWnd, GWL_EXSTYLE)), GetDpiForWindow(GameCore::g_hWnd));
        const LONG outerWidth = windowRect.right - windowRect.left;
        const LONG outerHeight = windowRect.bottom - windowRect.top;
        const LONG left = monitorInfo.rcWork.left + std::max(0L,
            (monitorInfo.rcWork.right - monitorInfo.rcWork.left - outerWidth) / 2);
        const LONG top = monitorInfo.rcWork.top + std::max(0L,
            (monitorInfo.rcWork.bottom - monitorInfo.rcWork.top - outerHeight) / 2);
        windowRect = {left, top, left + outerWidth, top + outerHeight};
    }

    SetWindowPos(GameCore::g_hWnd, nullptr, windowRect.left, windowRect.top,
        windowRect.right - windowRect.left, windowRect.bottom - windowRect.top,
        SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOACTIVATE);

    RECT clientRect = {};
    if (GetClientRect(GameCore::g_hWnd, &clientRect))
        Resize(static_cast<uint32_t>(clientRect.right), static_cast<uint32_t>(clientRect.bottom));
#endif
}

void Display::Resize(uint32_t width, uint32_t height)
{
    if (width && height)
        s_RequestedOutputSize = {width, height};
}

PixelSize Display::GetRequestedOutputSize()
{
    SetDisplayResolution();
    return s_RequestedOutputSize;
}

const FrameResolution& Display::GetFrameResolution()
{
    return s_FrameResolution;
}

static void EnsurePreDisplayBuffer(uint32_t width, uint32_t height)
{
    if (g_PreDisplayBuffer.GetResource() != nullptr &&
        g_PreDisplayBuffer.GetWidth() == width &&
        g_PreDisplayBuffer.GetHeight() == height)
        return;

    if (g_PreDisplayBuffer.GetResource() != nullptr)
    {
        g_CommandManager.IdleGPU();
        g_PreDisplayBuffer.Destroy();
    }
    g_PreDisplayBuffer.Create(L"PreDisplay Buffer", width, height, 1, SwapChainFormat);
}

static void DestroyPreDisplayBuffer()
{
    if (g_PreDisplayBuffer.GetResource() == nullptr)
        return;
    g_CommandManager.IdleGPU();
    g_PreDisplayBuffer.Destroy();
}

static void ResizeSwapChain(uint32_t width, uint32_t height)
{
    DEBUGPRINT("Changing display resolution to %ux%u", width, height);

    g_PreDisplayBuffer.Destroy();

    for (uint32_t i = 0; i < SWAP_CHAIN_BUFFER_COUNT; ++i)
        g_DisplayPlane[i].Destroy();

    ASSERT(s_SwapChain1 != nullptr);
    ASSERT_SUCCEEDED(s_SwapChain1->ResizeBuffers(SWAP_CHAIN_BUFFER_COUNT, width, height, SwapChainFormat, 0));

    for (uint32_t i = 0; i < SWAP_CHAIN_BUFFER_COUNT; ++i)
    {
        ComPtr<ID3D12Resource> DisplayPlane;
        ASSERT_SUCCEEDED(s_SwapChain1->GetBuffer(i, MY_IID_PPV_ARGS(&DisplayPlane)));
        g_DisplayPlane[i].CreateFromSwapChain(L"Primary SwapChain Buffer", DisplayPlane.Detach());
    }

    g_CurrentBuffer = 0;
}

void Display::ApplyFrameResolution(PixelSize outputSize, PixelSize reconstructionRenderSize)
{
    if (!outputSize.IsValid())
        return;

    const bool reconstruct = reconstructionRenderSize.IsValid();
    const PixelSize renderSize = reconstruct ? reconstructionRenderSize : outputSize;

    const bool renderChanged = renderSize != s_FrameResolution.renderSize;
    const bool outputChanged = outputSize != s_FrameResolution.outputSize;
    const bool hadReconstruction = g_ReconstructionOutput.GetResource() != nullptr;
    if (!renderChanged && !outputChanged && reconstruct == hadReconstruction)
        return;

    g_CommandManager.IdleGPU();
    if (outputSize != PixelSize{g_DisplayWidth, g_DisplayHeight})
        ResizeSwapChain(outputSize.width, outputSize.height);
    g_DisplayWidth = outputSize.width;
    g_DisplayHeight = outputSize.height;

    const PixelSize postSize = reconstruct ? outputSize : renderSize;
    const bool postChanged = !g_aBloomUAV1[0].GetResource() || postSize != s_PostEffectsSize;
    const bool recreateRecon = reconstruct && (outputChanged || !hadReconstruction);
    const bool destroyRecon = (!reconstruct && hadReconstruction) || recreateRecon;

    // Batch-destroy all resolution-dependent buffers before allocating replacements so
    // D3D12MA can reclaim whole 64 MiB RenderTargets blocks without transient peak doubling.
    g_HorizontalBuffer.Destroy();
    if (renderChanged)
        DestroySceneBuffers();
    if (outputChanged)
        g_OverlayBuffer.Destroy();
    if (destroyRecon)
        g_ReconstructionOutput.Destroy();
    if (postChanged)
        DestroyPostEffectsBuffers();

    if (renderChanged)
        CreateSceneBuffers(renderSize.width, renderSize.height);

    if (outputChanged)
        g_OverlayBuffer.Create(L"UI Overlay", outputSize.width, outputSize.height, 1, DXGI_FORMAT_R8G8B8A8_UNORM);

    if (recreateRecon)
    {
        g_ReconstructionOutput.SetAllowRenderTarget(false);
        g_ReconstructionOutput.Create(L"Reconstruction Output", outputSize.width, outputSize.height, 1, DXGI_FORMAT_R16G16B16A16_FLOAT);
    }

    if (postChanged)
    {
        CreatePostEffectsBuffers(postSize.width, postSize.height);
        s_PostEffectsSize = postSize;
    }

    s_FrameResolution = {renderSize, outputSize};
}

// Initialize the DirectX resources required to run.
void Display::Initialize(void)
{
    ASSERT(s_SwapChain1 == nullptr, "Graphics has already been initialized");

    Microsoft::WRL::ComPtr<IDXGIFactory4> dxgiFactory;
    ASSERT_SUCCEEDED(CreateDXGIFactory2(0, MY_IID_PPV_ARGS(&dxgiFactory)));

    g_DisplayWidth = s_RequestedOutputSize.width;
    g_DisplayHeight = s_RequestedOutputSize.height;
    DXGI_SWAP_CHAIN_DESC1 swapChainDesc = {};
    swapChainDesc.Width = g_DisplayWidth;
    swapChainDesc.Height = g_DisplayHeight;
    swapChainDesc.Format = SwapChainFormat;
    swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swapChainDesc.BufferCount = SWAP_CHAIN_BUFFER_COUNT;
    swapChainDesc.SampleDesc.Count = 1;
    swapChainDesc.SampleDesc.Quality = 0;
    swapChainDesc.Scaling = DXGI_SCALING_NONE;
    swapChainDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    swapChainDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    swapChainDesc.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;

    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fsSwapChainDesc = {};
    fsSwapChainDesc.Windowed = TRUE;

    ASSERT_SUCCEEDED(dxgiFactory->CreateSwapChainForHwnd(
        g_CommandManager.GetCommandQueue(),
        GameCore::g_hWnd,
        &swapChainDesc,
        &fsSwapChainDesc,
        nullptr,
        &s_SwapChain1));

#if CONDITIONALLY_ENABLE_HDR_OUTPUT
    {
        IDXGISwapChain4* swapChain = (IDXGISwapChain4*)s_SwapChain1;
        ComPtr<IDXGIOutput> output;
        ComPtr<IDXGIOutput6> output6;
        DXGI_OUTPUT_DESC1 outputDesc;
        UINT colorSpaceSupport;

        // Query support for ST.2084 on the display and set the color space accordingly
        if (SUCCEEDED(swapChain->GetContainingOutput(&output)) && SUCCEEDED(output.As(&output6)) &&
            SUCCEEDED(output6->GetDesc1(&outputDesc)) && outputDesc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 &&
            SUCCEEDED(swapChain->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, &colorSpaceSupport)) &&
            (colorSpaceSupport & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) &&
            SUCCEEDED(swapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)))
        {
            g_bEnableHDROutput = true;
            if (outputDesc.MaxLuminance >= 250.0f)
            {
                g_MaxDisplayLuminance = std::clamp(outputDesc.MaxLuminance, 250.0f, 10000.0f);
            }
        }
    }
#endif // End CONDITIONALLY_ENABLE_HDR_OUTPUT

    for (uint32_t i = 0; i < SWAP_CHAIN_BUFFER_COUNT; ++i)
    {
        ComPtr<ID3D12Resource> DisplayPlane;
        ASSERT_SUCCEEDED(s_SwapChain1->GetBuffer(i, MY_IID_PPV_ARGS(&DisplayPlane)));
        g_DisplayPlane[i].CreateFromSwapChain(L"Primary SwapChain Buffer", DisplayPlane.Detach());
    }

    s_PresentRS.Reset(4, 2);
    s_PresentRS[0].InitAsDescriptorRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0, 2);
    s_PresentRS[1].InitAsConstants(0, 6, D3D12_SHADER_VISIBILITY_ALL);
    s_PresentRS[2].InitAsBufferSRV(2, D3D12_SHADER_VISIBILITY_PIXEL);
    s_PresentRS[3].InitAsDescriptorRange(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 0, 2);
    s_PresentRS.InitStaticSampler(0, SamplerLinearClampDesc);
    s_PresentRS.InitStaticSampler(1, SamplerPointClampDesc);
    s_PresentRS.Finalize(L"Present");

    // Initialize PSOs
    s_BlendUIPSO.SetRootSignature(s_PresentRS);
    s_BlendUIPSO.SetRasterizerState( RasterizerTwoSided );
    s_BlendUIPSO.SetBlendState( BlendPreMultiplied );
    s_BlendUIPSO.SetDepthStencilState( DepthStateDisabled );
    s_BlendUIPSO.SetSampleMask(0xFFFFFFFF);
    s_BlendUIPSO.SetInputLayout(0, nullptr);
    s_BlendUIPSO.SetPrimitiveTopologyType(D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    s_BlendUIPSO.SetVertexShader( g_pScreenQuadPresentVS, sizeof(g_pScreenQuadPresentVS) );
    s_BlendUIPSO.SetPixelShader( g_pBufferCopyPS, sizeof(g_pBufferCopyPS) );
    s_BlendUIPSO.SetRenderTargetFormat(SwapChainFormat, DXGI_FORMAT_UNKNOWN);
    s_BlendUIPSO.Finalize();

    s_BlendUIHDRPSO = s_BlendUIPSO;
    s_BlendUIHDRPSO.SetPixelShader(g_pBlendUIHDRPS, sizeof(g_pBlendUIHDRPS));
    s_BlendUIHDRPSO.Finalize();

#define CreatePSO( ObjName, ShaderByteCode ) \
    ObjName = s_BlendUIPSO; \
    ObjName.SetBlendState( BlendDisable ); \
    ObjName.SetPixelShader(ShaderByteCode, sizeof(ShaderByteCode) ); \
    ObjName.Finalize();

    CreatePSO(PresentSDRPS, g_pPresentSDRPS);
    CreatePSO(CompositeSDRPS, g_pCompositeSDRPS);
    CreatePSO(ScaleAndCompositeSDRPS, g_pScaleAndCompositeSDRPS);
    CreatePSO(CompositeHDRPS, g_pCompositeHDRPS);
    CreatePSO(ScaleAndCompositeHDRPS, g_pScaleAndCompositeHDRPS);
    CreatePSO(MagnifyPixelsPS, g_pMagnifyPixelsPS);

    PresentHDRPS = PresentSDRPS;
    PresentHDRPS.SetPixelShader(g_pPresentHDRPS, sizeof(g_pPresentHDRPS));
    DXGI_FORMAT SwapChainFormats[2] = { DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM };
    PresentHDRPS.SetRenderTargetFormats(2, SwapChainFormats, DXGI_FORMAT_UNKNOWN );
    PresentHDRPS.Finalize();

#undef CreatePSO

    ApplyFrameResolution(s_RequestedOutputSize, {});

    ImageScaling::Initialize(SwapChainFormat);
}

void Display::Shutdown( void )
{
    s_SwapChain1->SetFullscreenState(FALSE, nullptr);
    s_SwapChain1->Release();
    s_SwapChain1 = nullptr;
    s_FrameResolution = {};
    s_PostEffectsSize = {};

    for (UINT i = 0; i < SWAP_CHAIN_BUFFER_COUNT; ++i)
        g_DisplayPlane[i].Destroy();

    g_PreDisplayBuffer.Destroy();
}

void Graphics::PreparePresentHDR(ColorBuffer& frameColor)
{
    GraphicsContext& Context = GraphicsContext::Begin(L"Present");

    const bool NeedsScaling = frameColor.GetWidth() != g_DisplayWidth || frameColor.GetHeight() != g_DisplayHeight;

    Context.SetRootSignature(s_PresentRS);
    Context.SetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    Context.TransitionResource(frameColor, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Context.SetDynamicDescriptor(0, 0, frameColor.GetSRV());

    ColorBuffer& Dest = DebugZoom == kDebugZoomOff ? g_DisplayPlane[g_CurrentBuffer] : g_PreDisplayBuffer;

    // On Windows, prefer scaling and compositing in one step via pixel shader
    Context.SetRootSignature(s_PresentRS);
    Context.TransitionResource(g_OverlayBuffer, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (DebugZoom == kDebugZoomOff)
    {
        Context.SetDynamicDescriptor(0, 1, g_OverlayBuffer.GetSRV());
        Context.SetPipelineState(NeedsScaling ? ScaleAndCompositeHDRPS : CompositeHDRPS);
    }
    else
    {
        Context.SetDynamicDescriptor(0, 1, GetDefaultTexture(kBlackTransparent2D));
        Context.SetPipelineState(NeedsScaling ? ScaleAndCompositeHDRPS : PresentHDRPS);
    }
    const float paperWhiteNits = std::max(static_cast<float>(g_HDRPaperWhite), 100.0f);
    const float maxBrightnessNits = std::max(static_cast<float>(g_MaxDisplayLuminance), paperWhiteNits);
    const uint32_t inputIsRec2020 =
        (PostEffects::IsFrameColorRec2020() && !Reconstruction::IsDiagnosticsPresentedThisFrame()) ? 1u : 0u;
    const struct
    {
        float PaperWhiteRatio;
        float MaxBrightness;
        float UVOffsetX;
        float UVOffsetY;
        uint32_t InputIsRec2020;
    } presentConstants =
    {
        paperWhiteNits / 10000.0f,
        maxBrightnessNits,
        0.7071f / frameColor.GetWidth(),
        0.7071f / frameColor.GetHeight(),
        inputIsRec2020
    };
    static_assert(sizeof(presentConstants) == 20, "Present HDR constants must fit 6 32-bit root constants.");
    Context.SetConstantArray(1, 5, &presentConstants);
    Context.TransitionResource(Dest, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Context.SetRenderTarget(Dest.GetRTV());
    Context.SetViewportAndScissor(0, 0, g_DisplayWidth, g_DisplayHeight);
    Context.Draw(3);

    // Magnify without stretching
    if (DebugZoom != kDebugZoomOff)
    {
        Context.SetPipelineState(MagnifyPixelsPS);
        Context.TransitionResource(g_PreDisplayBuffer, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        Context.TransitionResource(g_DisplayPlane[g_CurrentBuffer], D3D12_RESOURCE_STATE_RENDER_TARGET);
        Context.SetRenderTarget(g_DisplayPlane[g_CurrentBuffer].GetRTV());
        Context.SetDynamicDescriptor(0, 0, g_PreDisplayBuffer.GetSRV());
        Context.SetViewportAndScissor(0, 0, g_DisplayWidth, g_DisplayHeight);
        Context.SetConstants(1, 1.0f / ((int)DebugZoom + 1.0f));
        Context.Draw(3);

        CompositeOverlays(Context);
    }

    Context.TransitionResource(g_DisplayPlane[g_CurrentBuffer], D3D12_RESOURCE_STATE_PRESENT);

    // Close the final context to be executed before frame present.
    Context.Finish();
}

void Graphics::CompositeOverlays( GraphicsContext& Context )
{
    // Now blend (or write) the UI overlay
    Context.SetRootSignature(s_PresentRS);
    Context.TransitionResource(g_OverlayBuffer, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Context.SetDynamicDescriptor(0, 0, g_OverlayBuffer.GetSRV());
    Context.SetPipelineState(g_bEnableHDROutput ? s_BlendUIHDRPSO : s_BlendUIPSO);
    Context.SetConstants(1, (float)g_HDRPaperWhite / 10000.0f, (float)g_MaxDisplayLuminance);
    Context.Draw(3);
}

void Graphics::PreparePresentSDR(ColorBuffer& frameColor)
{
    GraphicsContext& Context = GraphicsContext::Begin(L"Present");

    Context.SetRootSignature(s_PresentRS);
    Context.SetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    // We're going to be reading these buffers to write to the swap chain buffer(s)
    Context.TransitionResource(frameColor, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Context.SetDynamicDescriptor(0, 0, frameColor.GetSRV());

    const bool NeedsScaling = frameColor.GetWidth() != g_DisplayWidth || frameColor.GetHeight() != g_DisplayHeight;

    // On Windows, prefer scaling and compositing in one step via pixel shader
    if (DebugZoom == kDebugZoomOff && (UpsampleFilter == kSharpening || !NeedsScaling))
    {
        Context.TransitionResource(g_OverlayBuffer, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        Context.SetDynamicDescriptor(0, 1, g_OverlayBuffer.GetSRV());
        Context.SetPipelineState(NeedsScaling ? ScaleAndCompositeSDRPS : CompositeSDRPS);
        Context.SetConstants(1, 0.7071f / frameColor.GetWidth(), 0.7071f / frameColor.GetHeight());
        Context.TransitionResource(g_DisplayPlane[g_CurrentBuffer], D3D12_RESOURCE_STATE_RENDER_TARGET);
        Context.SetRenderTarget(g_DisplayPlane[g_CurrentBuffer].GetRTV());
        Context.SetViewportAndScissor(0, 0, g_DisplayWidth, g_DisplayHeight);
        Context.Draw(3);
    }
    else
    {
        ColorBuffer& Dest = DebugZoom == kDebugZoomOff ? g_DisplayPlane[g_CurrentBuffer] : g_PreDisplayBuffer;

        // Scale or Copy
        if (NeedsScaling)
        {
            ImageScaling::Upscale(Context, Dest, frameColor, eScalingFilter((int)UpsampleFilter));
        }
        else
        {
            Context.SetPipelineState(PresentSDRPS);
            Context.TransitionResource(Dest, D3D12_RESOURCE_STATE_RENDER_TARGET);
            Context.SetRenderTarget(Dest.GetRTV());
            Context.SetViewportAndScissor(0, 0, frameColor.GetWidth(), frameColor.GetHeight());
            Context.Draw(3);
        }

        // Magnify without stretching
        if (DebugZoom != kDebugZoomOff)
        {
            Context.SetPipelineState(MagnifyPixelsPS);
            Context.TransitionResource(g_PreDisplayBuffer, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            Context.TransitionResource(g_DisplayPlane[g_CurrentBuffer], D3D12_RESOURCE_STATE_RENDER_TARGET);
            Context.SetRenderTarget(g_DisplayPlane[g_CurrentBuffer].GetRTV());
            Context.SetDynamicDescriptor(0, 0, g_PreDisplayBuffer.GetSRV());
            Context.SetViewportAndScissor(0, 0, g_DisplayWidth, g_DisplayHeight);
            Context.SetConstants(1, 1.0f / ((int)DebugZoom + 1.0f));
            Context.Draw(3);
        }

        CompositeOverlays(Context);
    }


    Context.TransitionResource(g_DisplayPlane[g_CurrentBuffer], D3D12_RESOURCE_STATE_PRESENT);

    // Close the final context to be executed before frame present.
    Context.Finish();
}

void Display::Present(ColorBuffer& frameColor)
{
    const bool needsScaling = frameColor.GetWidth() != g_DisplayWidth || frameColor.GetHeight() != g_DisplayHeight;
    if (DebugZoom != kDebugZoomOff)
        EnsurePreDisplayBuffer(g_DisplayWidth, g_DisplayHeight);
    else
        DestroyPreDisplayBuffer();

    const bool needsHorizontal = !g_bEnableHDROutput && needsScaling &&
        (UpsampleFilter == kBicubic || UpsampleFilter == kLanczos);
    if (needsHorizontal)
        EnsureHorizontalBuffer(g_DisplayWidth, frameColor.GetHeight());
    else
        DestroyHorizontalBuffer();

    if (g_bEnableHDROutput)
        PreparePresentHDR(frameColor);
    else
        PreparePresentSDR(frameColor);

    UINT PresentInterval = s_EnableVSync ? std::min(4, (int)Round(s_FrameTime * 60.0f)) : 0;

    s_SwapChain1->Present(PresentInterval, 0);

    g_CurrentBuffer = (g_CurrentBuffer + 1) % SWAP_CHAIN_BUFFER_COUNT;

    // Test robustness to handle spikes in CPU time
    //if (s_DropRandomFrames)
    //{
    //	if (std::rand() % 25 == 0)
    //		BusyLoopSleep(0.010);
    //}

    int64_t CurrentTick = SystemTime::GetCurrentTick();

    if (s_EnableVSync)
    {
        // With VSync enabled, the time step between frames becomes a multiple of 16.666 ms.  We need
        // to add logic to vary between 1 and 2 (or 3 fields).  This delta time also determines how
        // long the previous frame should be displayed (i.e. the present interval.)
        s_FrameTime = (s_LimitTo30Hz ? 2.0f : 1.0f) / 60.0f;
        if (s_DropRandomFrames)
        {
            if (std::rand() % 50 == 0)
                s_FrameTime += (1.0f / 60.0f);
        }
    }
    else
    {
        // When running free, keep the most recent total frame time as the time step for
        // the next frame simulation.  This is not super-accurate, but assuming a frame
        // time varies smoothly, it should be close enough.
        s_FrameTime = (float)SystemTime::TimeBetweenTicks(s_FrameStartTick, CurrentTick);
    }

    s_FrameStartTick = CurrentTick;

    ++s_FrameIndex;
    GpuMemory::SetCurrentFrameIndex(static_cast<uint32_t>(s_FrameIndex));

}

uint64_t Graphics::GetFrameCount(void)
{
    return s_FrameIndex;
}

float Graphics::GetFrameTime(void)
{
    return s_FrameTime;
}

float Graphics::GetFrameRate(void)
{
    return s_FrameTime == 0.0f ? 0.0f : 1.0f / s_FrameTime;
}
