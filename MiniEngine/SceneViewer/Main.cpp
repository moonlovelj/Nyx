#include "GameCore.h"
#include "CameraController.h"
#include "BufferManager.h"
#include "Camera.h"
#include "CommandContext.h"
#include "TemporalEffects.h"
#include "Reconstruction.h"
#include "EngineProfiling.h"
#include "MotionBlur.h"
#include "DepthOfField.h"
#include "PostEffects.h"
#include "SSAO.h"
#include "XeGTAO.h"
#include "SystemTime.h"
#include "TextRenderer.h"
#include "ParticleEffectManager.h"
#include "GameInput.h"
#include "glTF.h"
#include "Renderer.h"
#include "VirtualShadowMap.h"
#include "Model.h"
#include "ModelLoader.h"
#include "Display.h"
#include "LightManager.h"
#include "IBL.h"
#include "TextureConvert.h"
#include "ModelInstanceManager.h"
#include "GeometryStreaming.h"
#include "GpuMemory.h"
#include "TextureStreaming.h"
#include "imgui.h"
#include <chrono>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <system_error>
#include <wchar.h>

extern "C" {
	__declspec(dllexport) extern const UINT D3D12SDKVersion = 621; // Matches the Agility SDK version
	__declspec(dllexport) extern const char* D3D12SDKPath = ".\\D3D12\\";
}

using namespace GameCore;
using namespace Math;
using namespace Graphics;
using namespace std;

namespace
{
    constexpr uint32_t kSunStableShadowMapId = 1u;
    constexpr float kSunVsmFirstLevelExtent = 5.12f;
    BoolVar s_DisplayStreamingStats("Display Streaming Stats", true);
    std::string s_LastGpuMemDumpStatus = "None";

    bool ExecuteGpuMemoryDump(const std::filesystem::path& outputPath)
    {
        std::error_code ec;
        const std::filesystem::path absPath = std::filesystem::absolute(outputPath, ec);
        const std::filesystem::path finalPath = ec ? outputPath : absPath;

        if (!GpuMemory::DumpStatsJson(finalPath.wstring(), true))
        {
            s_LastGpuMemDumpStatus = "Failed: " + Utility::WideStringToUTF8(finalPath.filename().wstring());
            Utility::Print((L"[GpuMemory] Failed to write D3D12MA stats JSON: " + finalPath.wstring() + L"\n").c_str());
            return false;
        }

        const std::wstring pathStr = finalPath.wstring();
        const std::filesystem::path pngPath = std::filesystem::path(finalPath).replace_extension(L".png");
        s_LastGpuMemDumpStatus = "Saved: " + Utility::WideStringToUTF8(finalPath.filename().wstring());
        Utility::Print((L"[GpuMemory] Dumped D3D12MA stats JSON: " + pathStr + L"\n").c_str());
        Utility::Print((L"[GpuMemory] Visualize: python MiniEngine/Tools/GpuMemDumpVis/GpuMemDumpVis.py -o \"" +
            pngPath.wstring() + L"\" \"" + pathStr + L"\"\n").c_str());
        return true;
    }

    void TriggerGpuMemoryDump(void*)
    {
        const std::wstring filename = L"GpuMemDump_Frame" + std::to_wstring(Graphics::GetFrameCount()) + L".json";
        ExecuteGpuMemoryDump(std::filesystem::path(filename));
    }

    CallbackTrigger s_DumpGpuMemoryJson("Graphics/GPU Memory/Dump D3D12MA Stats JSON", TriggerGpuMemoryDump, nullptr);
    ReadOnlyVar s_LastGpuMemoryDump("Graphics/GPU Memory/Last Dump", []() { return s_LastGpuMemDumpStatus; });

    // Planckian locus (Kang et al. 2002) -> CIE XYZ -> Linear Rec.709, luminance-normalized.
    Vector3 ColorTemperatureToLinearRec709(float temperatureK)
    {
        const double T = std::clamp(static_cast<double>(temperatureK), 1667.0, 25000.0);
        const double invT = 1.0 / T;
        const double invT2 = invT * invT;
        const double invT3 = invT2 * invT;

        double x = 0.0;
        if (T <= 4000.0)
            x = -0.2661239e9 * invT3 - 0.2343589e6 * invT2 + 0.8776956e3 * invT + 0.179910;
        else
            x = -3.0258469e9 * invT3 + 2.1070379e6 * invT2 + 0.2226347e3 * invT + 0.240390;

        const double x2 = x * x;
        const double x3 = x2 * x;
        double y = 0.0;
        if (T <= 2222.0)
            y = -1.1063814 * x3 - 1.34811020 * x2 + 2.18555832 * x - 0.20219683;
        else if (T <= 4000.0)
            y = -0.9549476 * x3 - 1.37418593 * x2 + 2.09137015 * x - 0.16748867;
        else
            y = 3.0817580 * x3 - 5.87338670 * x2 + 3.75112997 * x - 0.37001483;

        const double X = x / y;
        const double Y = 1.0;
        const double Z = (1.0 - x - y) / y;

        float r = std::max(0.0f, static_cast<float>( 3.2404542 * X - 1.5371385 * Y - 0.4985314 * Z));
        float g = std::max(0.0f, static_cast<float>(-0.9692660 * X + 1.8760108 * Y + 0.0415560 * Z));
        float b = std::max(0.0f, static_cast<float>( 0.0556434 * X - 0.2040259 * Y + 1.0572252 * Z));

        const float luma = 0.2126f * r + 0.7152f * g + 0.0722f * b;
        if (luma > 1e-6f)
        {
            const float invLuma = 1.0f / luma;
            r *= invLuma;
            g *= invLuma;
            b *= invLuma;
        }
        return Vector3(r, g, b);
    }
}

class SceneViewer : public GameCore::IGameApp
{
public:

    SceneViewer()
    {
    }

    virtual void Startup( void ) override;
    virtual void Cleanup( void ) override;

    virtual void Update( float deltaT ) override;
    virtual void RenderScene( void ) override;
    virtual void RenderUI( class GraphicsContext& ) override;
    PixelSize GetReconstructionRenderSize(PixelSize outputSize) override
    {
        return Reconstruction::PrepareFrame(outputSize, Renderer::IsDiscreteDebugView());
    }
    TemporalEffects::Mode GetTemporalMode() const override { return Reconstruction::GetStatus().actualMode; }
    void ReloadModel( const std::wstring& filePath, bool useOrbit, uint32_t instanceCount = 1 );
    void QueueModelReload( const std::wstring& filePath, bool useOrbit );

private:
	Camera m_PrevCamera;
	Camera m_Camera;
    Renderer::ViewConstants m_PreviousView;
    bool m_HasPreviousFrame = false;
    bool m_UsingglTFCamera = false;
    float m_CameraCutDistance = 1.0f;
    unique_ptr<CameraController> m_CameraController;

    D3D12_VIEWPORT m_MainViewport;
    D3D12_RECT m_MainScissor;

    float m_PreviousSunOrientation = 0.0f;
    float m_PreviousSunInclination = 0.0f;
    uint32_t m_SunVsmAddressGeneration = 0;
    bool m_HasSunVsmAddressGeneration = false;

    bool m_ShowLoadingUI = false;
    bool m_LoadPending = false;
    int m_LoadDelayFrames = 0;
    bool m_PendingUseOrbit = false;
    std::wstring m_PendingModelPath;
    std::wstring m_AutoDumpGpuMemPath;
    uint32_t m_AutoDumpGpuMemDelayFrames = 0;

    GpuMemory::MemorySnapshot m_CachedGpuMemSnapshot{};
    Graphics::VideoMemoryInfo m_CachedVideoMemInfo{};
    Graphics::VideoMemoryPressure m_CachedVideoMemPressure = Graphics::VideoMemoryPressure::Ample;
    std::chrono::steady_clock::time_point m_LastGpuMemSnapshotTime{};
    bool m_HasGpuMemSnapshot = false;
};

int wmain(int /*argc*/, wchar_t** /*argv*/)
{
    return GameCore::RunApplication(SceneViewer(), L"SceneViewer", GetModuleHandle(nullptr), SW_SHOWDEFAULT);
}

BoolVar g_EnableSunLight("Viewer/Lighting/Enable Sun Light", true);
ExpVar g_SunLightIntensity("Viewer/Lighting/Sun Light Intensity", 12.0f, -5.0f, 20.0f, 0.1f); // unit: lx
NumVar g_SunColorTemperatureK("Viewer/Lighting/Sun Color Temperature (K)", 5600.0f, 2000.0f, 12000.0f, 100.0f);
NumVar g_SunOrientation("Viewer/Lighting/Sun Orientation", -0.5f, -100.0f, 100.0f, 0.1f );
NumVar g_SunInclination("Viewer/Lighting/Sun Inclination", 0.75f, 0.0f, 1.0f, 0.01f);
NumVar g_SunAngularDiameter("Viewer/Lighting/Sun Angular Diameter", 0.5357f, 0.0f, 5.0f, 0.01f);
BoolVar g_EnableSunVsmSampling("Viewer/Lighting/Enable Sun VSM Sampling", true);
BoolVar g_InvalidateSunVsmCache("Viewer/Lighting/Invalidate VSM Cache", false);
//NumVar g_SunLightSize("Viewer/Lighting/Sun Light Size", 0.5f, 0.0f, 2.0f, 0.1f);
BoolVar g_UseglTFCamera("Camera/Use glTF Camera", false);
BoolVar g_LockCamera("Camera/Lock Camera", false);
BoolVar g_PauseAnimations("Application/Pause Animations", false);

void ChangeIBLSet(EngineVar::ActionType);
void ChangeIBLBias(EngineVar::ActionType);
void ChangeGltfSet(EngineVar::ActionType);

//DynamicEnumVar g_IBLSet("Viewer/Lighting/Environment", ChangeIBLSet)ModelInstanceManager;
std::vector<std::pair<TextureRef, TextureRef>> g_IBLTextures;
//NumVar g_IBLBias("Viewer/Lighting/Gloss Reduction", 2.0f, 0.0f, 10.0f, 1.0f, ChangeIBLBias);

std::vector<TextureRef> g_IBLHDRITextures;
DynamicEnumVar g_IBLSet("Application/IBL", ChangeIBLSet);

DynamicEnumVar g_GltfSet("Application/GLTF", ChangeGltfSet);
std::vector<std::wstring> g_GltfFiles;
static bool g_ForceRebuild = false;
static SceneViewer* g_SceneViewer = nullptr;

void ChangeIBLSet(EngineVar::ActionType)
{
	int setIdx = g_IBLSet - 1;
    if (setIdx < 0)
    {
        IBL::ChangeIBL(nullptr);
    }
    else
    {
        auto IBLHDRITexture = g_IBLHDRITextures[setIdx];
        IBL::ChangeIBL(IBLHDRITexture);
    }

    Renderer::SetIBLTextures();
}

void ChangeIBLBias(EngineVar::ActionType)
{
    //Renderer::SetIBLBias(g_IBLBias);
}

void ChangeGltfSet(EngineVar::ActionType)
{
    if (g_SceneViewer == nullptr)
        return;

    int setIdx = g_GltfSet - 1;
    if (setIdx < 0)
    {
        g_SceneViewer->QueueModelReload(L"Assets/bunny/bunny.gltf", false);
        return;
    }

    if (setIdx >= (int)g_GltfFiles.size())
        return;

    g_SceneViewer->QueueModelReload(g_GltfFiles[setIdx], false);
}

namespace
{
    bool DirectoryExists(const std::filesystem::path& path)
    {
        std::error_code ec;
        return std::filesystem::exists(path, ec) && std::filesystem::is_directory(path, ec);
    }

    bool IsSceneViewerResourceRoot(const std::filesystem::path& path)
    {
        return DirectoryExists(path / L"Assets") && DirectoryExists(path / L"Textures" / L"HDRIs");
    }

    void EnsureSceneViewerResourceRoot()
    {
        wchar_t cwdBuffer[MAX_PATH] = {};
        GetCurrentDirectoryW(_countof(cwdBuffer), cwdBuffer);
        std::filesystem::path cwd(cwdBuffer);
        if (IsSceneViewerResourceRoot(cwd))
        {
            Utility::Printf("Resource root: %ws\n", cwd.c_str());
            return;
        }

        wchar_t modulePath[MAX_PATH] = {};
        DWORD modulePathLen = GetModuleFileNameW(nullptr, modulePath, _countof(modulePath));
        if (modulePathLen == 0 || modulePathLen >= _countof(modulePath))
        {
            Utility::Printf("Warning: Unable to query executable path for resource root detection.\n");
            return;
        }

        const std::filesystem::path exeDir = std::filesystem::path(modulePath).parent_path();
        std::vector<std::filesystem::path> candidates;

        for (std::filesystem::path probe = exeDir;;)
        {
            candidates.push_back(probe);
            candidates.push_back(probe / L"SceneViewer");
            candidates.push_back(probe / L"MiniEngine" / L"SceneViewer");

            std::filesystem::path parent = probe.parent_path();
            if (parent == probe)
                break;
            probe = parent;
        }

        for (const std::filesystem::path& candidate : candidates)
        {
            if (!IsSceneViewerResourceRoot(candidate))
                continue;

            std::error_code ec;
            std::filesystem::path normalized = std::filesystem::weakly_canonical(candidate, ec);
            const std::wstring target = ec ? candidate.wstring() : normalized.wstring();
            if (SetCurrentDirectoryW(target.c_str()))
            {
                Utility::Printf("Resource root: %ws\n", target.c_str());
            }
            else
            {
                Utility::Printf("Warning: Failed to switch working directory to %ws\n", target.c_str());
            }
            return;
        }

        Utility::Printf("Warning: SceneViewer resource root not found. cwd=%ws exeDir=%ws\n", cwd.c_str(), exeDir.c_str());
    }
}

void LoadIBLHDRITextures()
{
    Utility::Printf("Loading IBL hdri environment maps\n");

    g_IBLSet.AddEnum(L"None");

    WIN32_FIND_DATA ffd;
    HANDLE hFind = FindFirstFile(L"Textures/HDRIs/*.hdr", &ffd);

    if (hFind != INVALID_HANDLE_VALUE) do
    {
        if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;

        std::wstring baseFile = ffd.cFileName;
		CompileTextureOnDemand(L"Textures/HDRIs/" + baseFile, TexConversionFlags::kQualityBC);
    }
    while (FindNextFile(hFind, &ffd) != 0);


    hFind = FindFirstFile(L"Textures/HDRIs/*.dds", &ffd);
	if (hFind != INVALID_HANDLE_VALUE) do
	{
		if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			continue;

		std::wstring baseFile = ffd.cFileName;
        TextureRef hdriTex = TextureManager::LoadDDSFromFile(L"Textures/HDRIs/" + baseFile);
		if (hdriTex.IsValid())
		{
			g_IBLHDRITextures.push_back(hdriTex);
			g_IBLSet.AddEnum(baseFile);
		}
	} while (FindNextFile(hFind, &ffd) != 0);

    FindClose(hFind);

    if (g_IBLHDRITextures.size() > 0)
		g_IBLSet.Increment();

    Utility::Printf("Found %u IBL hdri environment map \n", g_IBLHDRITextures.size());
}

void CollectGltfFiles(const std::wstring& rootPath, const std::wstring& relativePath)
{
    std::wstring searchPath = rootPath;
    if (!relativePath.empty())
        searchPath += L"\\" + relativePath;
    searchPath += L"\\*";

    WIN32_FIND_DATA ffd;
    HANDLE hFind = FindFirstFile(searchPath.c_str(), &ffd);
    if (hFind == INVALID_HANDLE_VALUE)
        return;

    do
    {
        if (ffd.cFileName[0] == L'.')
            continue;

        if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            std::wstring subPath = relativePath.empty() ? ffd.cFileName : relativePath + L"\\" + ffd.cFileName;
            CollectGltfFiles(rootPath, subPath);
            continue;
        }

        const wchar_t* ext = wcsrchr(ffd.cFileName, L'.');
        if (ext == nullptr || _wcsicmp(ext, L".gltf") != 0)
            continue;

        std::wstring relPath = relativePath.empty() ? ffd.cFileName : relativePath + L"\\" + ffd.cFileName;
        std::wstring displayPath = relPath;
        std::replace(displayPath.begin(), displayPath.end(), L'\\', L'/');

        g_GltfFiles.push_back(rootPath + L"\\" + relPath);
        g_GltfSet.AddEnum(displayPath);
    } while (FindNextFile(hFind, &ffd) != 0);

    FindClose(hFind);
}

void LoadGltfFiles()
{
    Utility::Printf("Loading glTF files under Assets\n");

    g_GltfFiles.clear();
    g_GltfSet.AddEnum(L"Default");

    CollectGltfFiles(L"Assets", L"");

    Utility::Printf("Found %u glTF files under Assets\n", (uint32_t)g_GltfFiles.size());
}

void SceneViewer::ReloadModel(const std::wstring& filePath, bool useOrbit, uint32_t instanceCount)
{
    GraphicsContext& resetContext = GraphicsContext::Begin(L"Reset VSM");
    Renderer::VirtualShadowMap::Reset(resetContext);
    resetContext.Finish(true);

    // Release the streaming handle before LoadModel can rebuild the same cache.
    if (ModelInstanceManager::GetNumModelInstances() > 0)
        ModelInstanceManager::Cleanup();

    m_HasPreviousFrame = false;
    m_HasGpuMemSnapshot = false;
    PostEffects::ResetExposureAdaptation();
    TemporalEffects::InvalidateHistory(TemporalEffects::ResetReason::SceneReloaded);
    auto model = Renderer::LoadModel(filePath, g_ForceRebuild);
    if (model == nullptr)
    {
        Utility::Printf("Error: Failed to load model %ws\n", filePath.c_str());
        return;
    }

    if (!ModelInstanceManager::Initialize(model, instanceCount))
    {
        Utility::Printf(L"Error: model initialization failed: %ls\n", filePath.c_str());
        return;
    }
    const Vector3 sceneCenter = ModelInstanceManager::GetInstanceDistributionCenter();
    const Vector3 sceneHalfExtents = ModelInstanceManager::GetInstanceDistributionHalfExtents();
    const float sceneRadius = std::max(ModelInstanceManager::GetInstanceDistributionRadius() * 0.1f, 0.01f);
    m_CameraCutDistance = std::max(sceneRadius, 1.0f);
    //const float lightExtent = std::max(ModelInstanceManager::GetInstanceDistributionRadius() * 0.25f, 5.0f);
    //const Vector3 lightHalfExtents = Max(sceneHalfExtents, Vector3(lightExtent));
    //Lighting::CreateRandomLights(sceneCenter - lightHalfExtents, sceneCenter + lightHalfExtents);

    const float halfX = std::max(static_cast<float>(sceneHalfExtents.GetX()), 5.f);
    const float halfZ = std::max(static_cast<float>(sceneHalfExtents.GetZ()), 5.f);
    const Vector3 cornerCenter = sceneCenter + Vector3(halfX, 0.0f, halfZ);
    const Vector3 eye = cornerCenter + std::max((float)model->m_BoundingSphere.GetRadius()* 0.4f, 5.f) * Normalize(Vector3(0.5f, 0.2f, 0.0f));
    m_Camera.SetEyeAtUp(eye, sceneCenter, Vector3(kYUnitVector));

    const float farClip = std::clamp(ModelInstanceManager::GetInstanceDistributionRadius(), 1000.0f, 100000.0f);
    m_Camera.SetZRange(0.01f, farClip);

    if (useOrbit)
    {
        m_CameraController.reset(new OrbitCamera(m_Camera, BoundingSphere(sceneCenter, sceneRadius), Vector3(kYUnitVector)));
    }
    else
    {
        FlyingFPSCamera* flyingCamera = new FlyingFPSCamera(m_Camera, Vector3(kYUnitVector));
        const float cameraMoveSpeed = std::max(sceneRadius * 0.2f, 0.1f);
        flyingCamera->SetMoveSpeed(cameraMoveSpeed);
        flyingCamera->SetStrafeSpeed(cameraMoveSpeed);
        m_CameraController.reset(flyingCamera);
    }
}

void SceneViewer::QueueModelReload( const std::wstring& filePath, bool useOrbit )
{
    m_PendingModelPath = filePath;
    m_PendingUseOrbit = useOrbit;
    m_LoadPending = true;
    m_LoadDelayFrames = 1;
    m_ShowLoadingUI = true;
}

void SceneViewer::Startup( void )
{
    // Setup your data

    EnsureSceneViewerResourceRoot();
    Reconstruction::Initialize();

    MotionBlur::Enable = false;
    TemporalEffects::EnableTAA = true;
    XeGTAO::Enable = true;
    PostEffects::BloomEnable = true;
    PostEffects::EnableAdaptation = true;

    g_SceneViewer = this;
    
    Renderer::Initialize();

    LoadIBLHDRITextures();

    if (g_IBLHDRITextures.size() > 0)
    {
        IBL::InitializeResources(g_IBLHDRITextures[0]);
    }
    else
    {
        IBL::InitializeResources(nullptr);
    }

    Renderer::SetIBLTextures();

    LoadGltfFiles();

    std::wstring gltfFileName;

    uint32_t rebuildValue;
    if (CommandLineArgs::GetInteger(L"rebuild", rebuildValue))
        g_ForceRebuild = rebuildValue != 0;
    else
        g_ForceRebuild = false;

    uint32_t instanceCount = 1;
    if (CommandLineArgs::GetInteger(L"instances", instanceCount))
        instanceCount = std::clamp(instanceCount, 1u, 1000000u);

    if (CommandLineArgs::GetString(L"dumpGpuMem", m_AutoDumpGpuMemPath) && !m_AutoDumpGpuMemPath.empty())
        m_AutoDumpGpuMemDelayFrames = 10;

    if (CommandLineArgs::GetString(L"model", gltfFileName))
        ReloadModel(gltfFileName, false, instanceCount);
    else
        ReloadModel(L"Assets/bunny/bunny.gltf", false, 10000);
}

void SceneViewer::Cleanup( void )
{
    Reconstruction::Shutdown();
    // Free up resources in an orderly fashion
	ModelInstanceManager::Cleanup();

    g_IBLTextures.clear();

    g_IBLHDRITextures.clear();
    g_GltfFiles.clear();
    g_SceneViewer = nullptr;

    IBL::Shutdown();
    Renderer::Shutdown();
    Lighting::Shutdown();
}

namespace Graphics
{
    extern EnumVar DebugZoom;
}

void SceneViewer::Update( float deltaT )
{
    ScopedTimer _prof(L"Update State");

    if (GameInput::IsFirstPressed(GameInput::kLShoulder))
        DebugZoom.Decrement();
    else if (GameInput::IsFirstPressed(GameInput::kRShoulder))
        DebugZoom.Increment();

    if (m_LoadPending)
    {
        if (m_LoadDelayFrames > 0)
        {
            --m_LoadDelayFrames;
        }
        else
        {
            ReloadModel(m_PendingModelPath, m_PendingUseOrbit);
            m_LoadPending = false;
            m_ShowLoadingUI = false;
        }
    }

    const size_t NumCameras = ModelInstanceManager::GetNumModelInstances() > 0
        ? ModelInstanceManager::GetModelInstance(0).GetNumCameras() : 0;
    const bool bUseglTFCamera = NumCameras > 0 && g_UseglTFCamera;
    if (bUseglTFCamera != m_UsingglTFCamera)
        TemporalEffects::InvalidateHistory(TemporalEffects::ResetReason::CameraCut);
    m_UsingglTFCamera = bUseglTFCamera;

    const FrameResolution& resolution = Display::GetFrameResolution();
    m_Camera.SetAspectRatio(static_cast<float>(resolution.outputSize.height) / resolution.outputSize.width);
    if (g_LockCamera)
    {
        if (m_CameraController) m_CameraController->ResetMomentum();
        m_Camera.Update();
    }
    else if (!bUseglTFCamera && m_CameraController)
        m_CameraController->Update(deltaT);

    GraphicsContext& gfxContext = GraphicsContext::Begin(L"Scene Update");

    // Freeze animation time while keeping transforms and GPU scene data up to date.
    ModelInstanceManager::Update(gfxContext, g_PauseAnimations ? 0.0f : deltaT);

    gfxContext.Finish();
    
	if (bUseglTFCamera && !g_LockCamera)
	{
		std::shared_ptr<Math::Camera> Camera = ModelInstanceManager::GetModelInstance(0).GetCameras()[0];
		m_Camera.SetFOV(Camera->GetFOV());
		m_Camera.SetZRange(Camera->GetNearClip(), Camera->GetFarClip());
		m_Camera.SetPosition(Camera->GetPosition());
		m_Camera.SetLookDirection(Camera->GetForwardVec(), Camera->GetUpVec());
		m_Camera.Update();
	}

    // Sample offsets are applied by RenderView's projection, never by the viewport.
    m_MainViewport.TopLeftX = m_MainViewport.TopLeftY = 0.0f;

    m_MainViewport.Width = (float)resolution.renderSize.width;
    m_MainViewport.Height = (float)resolution.renderSize.height;
    m_MainViewport.MinDepth = 0.0f;
    m_MainViewport.MaxDepth = 1.0f;

    m_MainScissor.left = 0;
    m_MainScissor.top = 0;
    m_MainScissor.right = (LONG)resolution.renderSize.width;
    m_MainScissor.bottom = (LONG)resolution.renderSize.height;

	GeometryStreaming::Update(TemporalEffects::GetFrameIndex());
}

void SceneViewer::RenderScene( void )
{
    if (m_MainViewport.Width <= 0.0f || m_MainViewport.Height <= 0.0f)
    {
        TemporalEffects::InvalidateHistory(TemporalEffects::ResetReason::RenderInterrupted);
        return;
    }
    GraphicsContext& gfxContext = GraphicsContext::Begin(L"Scene Render");
    if (ModelInstanceManager::GetNumModelInstances() == 0)
    {
        TemporalEffects::InvalidateHistory(TemporalEffects::ResetReason::RenderInterrupted);
        gfxContext.TransitionResource(g_SceneColorBuffer, D3D12_RESOURCE_STATE_RENDER_TARGET, true);
        gfxContext.ClearColor(g_SceneColorBuffer);
        gfxContext.Finish();
        Reconstruction::Render(false);
        return;
    }

    uint32_t FrameIndex = TemporalEffects::GetFrameIndexMod2();
    const D3D12_VIEWPORT& viewport = m_MainViewport;
    const D3D12_RECT& scissor = m_MainScissor;

    // Camera remains unjittered; retain matrices from the last submitted render view.
    Renderer::RenderView mainView;
    mainView.SetCamera(m_Camera);
    mainView.SetViewport(viewport);
    const PixelSize outputSize = Display::GetFrameResolution().outputSize;
    mainView.SetLodResolution(outputSize.width, outputSize.height);
    mainView.SetMaterialMipBias(Reconstruction::GetMaterialMipBias() + TextureStreaming::GetAdaptiveMipBias());
    mainView.SetScissor(scissor);
    mainView.SetHZBSize(Renderer::GetCurrentHZB());
    const auto& temporal = TemporalEffects::GetFrameState();
    mainView.SetTemporalJitter(temporal.jitter.x, temporal.jitter.y);

    auto resetReasons = TemporalEffects::ResetReason::None;
    if (m_HasPreviousFrame)
    {
        const Matrix4& projection = m_Camera.GetProjMatrix();
        const Matrix4& previousProjection = m_PrevCamera.GetProjMatrix();
        if (!DirectX::XMVector4Equal(projection.GetX(), previousProjection.GetX()) ||
            !DirectX::XMVector4Equal(projection.GetY(), previousProjection.GetY()) ||
            !DirectX::XMVector4Equal(projection.GetZ(), previousProjection.GetZ()) ||
            !DirectX::XMVector4Equal(projection.GetW(), previousProjection.GetW()))
            resetReasons = resetReasons | TemporalEffects::ResetReason::ProjectionChanged;
        if (static_cast<float>(Length(m_Camera.GetPosition() - m_PrevCamera.GetPosition())) > m_CameraCutDistance ||
            static_cast<float>(Dot(m_Camera.GetForwardVec(), m_PrevCamera.GetForwardVec())) < 0.5f ||
            static_cast<float>(Dot(m_Camera.GetUpVec(), m_PrevCamera.GetUpVec())) < 0.5f)
            resetReasons = resetReasons | TemporalEffects::ResetReason::CameraCut;
    }
    else
        resetReasons = resetReasons | TemporalEffects::ResetReason::FirstFrame;
    const bool historyValid = TemporalEffects::PrepareFrame(gfxContext, resetReasons);
    mainView.SetPreviousView(historyValid ? &m_PreviousView : nullptr);
    const Renderer::ViewConstants& viewConstants = mainView.GetConstants();
    const float jitterDeltaX = temporal.previousJitter.x - temporal.jitter.x;
    const float jitterDeltaY = temporal.previousJitter.y - temporal.jitter.y;

    ParticleEffectManager::Update(gfxContext.GetComputeContext(), Graphics::GetFrameTime());

    // gfxContext.TransitionResource(g_SceneColorBuffer, D3D12_RESOURCE_STATE_RENDER_TARGET, true);
    // gfxContext.ClearColor(g_SceneColorBuffer);
    // gfxContext.SetRenderTarget(g_SceneColorBuffer.GetRTV());
    // gfxContext.SetViewportAndScissor(0, 0, g_SceneColorBuffer.GetWidth(), g_SceneColorBuffer.GetHeight());

    // Rendering something
    if (ModelInstanceManager::GetNumModelInstances() > 0)
    {
        IBL::Precompute(gfxContext);
        
         // Update global constants
        const float sunOrientation = g_SunOrientation;
        const float sunInclination = g_SunInclination;
        float costheta = cosf(sunOrientation);
        float sintheta = sinf(sunOrientation);
        float cosphi = cosf(sunInclination * 3.14159f * 0.5f);
        float sinphi = sinf(sunInclination * 3.14159f * 0.5f);

        Vector3 SunDirection = Normalize(Vector3( costheta * cosphi, sinphi, sintheta * cosphi ));

        // Retain the azimuth to keep the light basis continuous at the poles.
        const Vector3 sunRight(sintheta, 0.0f, -costheta);
        const Vector3 sunUp = Cross(SunDirection, sunRight);

        uint32_t tileCountX = Math::DivideByMultiple(g_SceneColorBuffer.GetWidth(), Lighting::LightGridDim);
        uint32_t tileCountY = Math::DivideByMultiple(g_SceneColorBuffer.GetHeight(), Lighting::LightGridDim);

        const bool enableSunLight = g_EnableSunLight;
        Renderer::FrameConstants frameConstants;
        frameConstants.EnableSunVsmSampling = (enableSunLight && g_EnableSunVsmSampling) ? 1u : 0u;
        TextureStreaming::UpdateSceneStreaming(gfxContext);
        Renderer::VirtualShadowMap::BeginFrame();

        Renderer::VirtualShadowMap::DirectionalVsmClipmapDesc vsmClipmapDesc;
        vsmClipmapDesc.WorldToLightRotation = Transpose(Matrix3(sunRight, sunUp, SunDirection));
        vsmClipmapDesc.OriginWS = m_Camera.GetPosition();
        vsmClipmapDesc.FirstLevelExtent = kSunVsmFirstLevelExtent;
        vsmClipmapDesc.LevelCount = Renderer::VirtualShadowMap::kMaxDirectionalClipmapLevels;
        vsmClipmapDesc.LightAngularRadiusTan = std::tanf(
            0.5f * g_SunAngularDiameter * DirectX::XM_PI / 180.0f);
        vsmClipmapDesc.StableShadowMapId = kSunStableShadowMapId;
        if (!m_HasSunVsmAddressGeneration || sunOrientation != m_PreviousSunOrientation ||
            sunInclination != m_PreviousSunInclination)
        {
            ++m_SunVsmAddressGeneration;
            m_PreviousSunOrientation = sunOrientation;
            m_PreviousSunInclination = sunInclination;
            m_HasSunVsmAddressGeneration = true;
        }
        vsmClipmapDesc.AddressGeneration = m_SunVsmAddressGeneration;
        frameConstants.SunVsmClipmapId = Renderer::VirtualShadowMap::AddDirectionalClipmap(vsmClipmapDesc, mainView);
        for (const SceneObjectUpdate& update : ModelInstanceManager::GetSceneObjectUpdates())
        {
            Renderer::VirtualShadowMap::QueueInvalidationBounds(update.PreviousBoundsWS);
            if (!DirectX::XMVector3Equal(update.PreviousBoundsWS.GetMin(), update.CurrentBoundsWS.GetMin()) ||
                !DirectX::XMVector3Equal(update.PreviousBoundsWS.GetMax(), update.CurrentBoundsWS.GetMax()))
            {
                Renderer::VirtualShadowMap::QueueInvalidationBounds(update.CurrentBoundsWS);
            }
        }
        if (g_InvalidateSunVsmCache &&
            frameConstants.SunVsmClipmapId != Renderer::VirtualShadowMap::kInvalidViewId)
        {
            Renderer::VirtualShadowMap::MarkClipmapDirty(frameConstants.SunVsmClipmapId);
            g_InvalidateSunVsmCache = false;
        }
        frameConstants.SunDirection = SunDirection;
        frameConstants.SunIntensity = enableSunLight
            ? ColorTemperatureToLinearRec709(g_SunColorTemperatureK) * Scalar(g_SunLightIntensity)
            : Vector3(kZero);
        frameConstants.InvTileDim = Vector4(
            1.0f / Lighting::LightGridDim,
            1.0f / Lighting::LightGridDim,
            0.0f,
            0.0f);
        frameConstants.TileCount[0] = tileCountX;
        frameConstants.TileCount[1] = tileCountY;
        frameConstants.TileCount[2] = 0;
        frameConstants.TileCount[3] = 0;
        frameConstants.FirstLightIndex[0] = Lighting::m_FirstConeLight;
        frameConstants.FirstLightIndex[1] = Lighting::m_FirstConeShadowedLight;
        frameConstants.FirstLightIndex[2] = 0;
        frameConstants.FirstLightIndex[3] = 0;
        frameConstants.FrameIndexMod2 = TemporalEffects::GetFrameIndexMod2();
        frameConstants.IBLLutTextureSize = IBL::g_IBLLutSize;
        frameConstants.IBLSpecularLDMapMipCount = IBL::g_IBLSpecularLDMapMipCount;
        frameConstants.BindlessResourcesBaseIndex = Renderer::GetBindlessResourcesBaseOffset();

        // Begin rendering depth
        gfxContext.TransitionResource(g_SceneDepthBuffer, D3D12_RESOURCE_STATE_DEPTH_WRITE, true);
        gfxContext.ClearDepth(g_SceneDepthBuffer);

        {
            Renderer::UpdateGlobalDescriptors();

            // Legacy local-light grid path disabled until Mega Lights replaces it.
            // Lighting::FillLightGrid(gfxContext, m_Camera, mainView);
            
            ScopedTimer _outerprof(L"Main Render", gfxContext);

            gfxContext.TransitionResource(g_SceneColorBuffer, D3D12_RESOURCE_STATE_RENDER_TARGET, true);
            gfxContext.ClearColor(g_SceneColorBuffer);

            TextureStreaming::BeginSceneFeedbackCapture(gfxContext);

            Renderer::RenderVisibility(gfxContext, mainView, frameConstants);

            Renderer::VirtualShadowMap::MarkRequestedPages(gfxContext, mainView);
            Renderer::VirtualShadowMap::AllocateRequestedPages(gfxContext);
            Renderer::VirtualShadowMap::BuildPhysicalPageRenderData(gfxContext);

            Renderer::ResolveVBufferToGBuffer(gfxContext, mainView, frameConstants);

            Renderer::VirtualShadowMap::RenderDirectionalPhysicalPagesDepth(gfxContext, frameConstants);

            TextureStreaming::ResolveSceneFeedbackCapture(gfxContext);

            XeGTAO::Render(gfxContext, viewConstants.ProjMatrix);

            Lighting::RenderDeferredLighting(gfxContext, mainView, frameConstants);

            Renderer::DrawSkybox(gfxContext, mainView, frameConstants);

        }
    }

    SSAO::LinearizeZ(gfxContext.GetComputeContext(), m_Camera, FrameIndex);

    // Camera velocity covers the whole image; rigid object motion replaces its visible pixels.
    const Matrix4 reprojection = historyValid
        ? viewConstants.PrevViewProjMatrix * viewConstants.InverseViewProjMatrix : Matrix4(kIdentity);
    const Matrix4 skyReprojection = historyValid
        ? viewConstants.PrevProjMatrix * Matrix4(viewConstants.PrevViewMatrix.Get3x3()) *
            Matrix4(Transpose(viewConstants.ViewMatrix.Get3x3())) * Invert(viewConstants.ProjMatrix)
        : Matrix4(kIdentity);
    EngineProfiling::BeginBlock(L"Reconstruction Motion Vectors", &gfxContext);
    MotionBlur::GenerateCameraVelocityBuffer(gfxContext, reprojection,
        m_Camera.GetNearClip(), m_Camera.GetFarClip(), true, jitterDeltaX, jitterDeltaY, &skyReprojection);
    Renderer::GenerateObjectVelocity(gfxContext, mainView, m_Camera.GetFarClip());
    EngineProfiling::EndBlock(&gfxContext);

    PostEffects::PrepareExposure(gfxContext);
    TemporalEffects::ResolveImage(gfxContext);

    // These legacy passes operate before reconstruction and are not yet adapted
    // for DLSS inputs. Leave user settings intact so native rendering restores them.
    if (!TemporalEffects::UsesDlss() && !Reconstruction::GetStatus().nativeDebugView)
    {
        ParticleEffectManager::Render(gfxContext, m_Camera, g_SceneColorBuffer, g_SceneDepthBuffer, g_LinearDepth[FrameIndex]);

        // Until I work out how to couple these two, it's "either-or".
        if (DepthOfField::Enable)
            DepthOfField::Render(gfxContext, m_Camera.GetNearClip(), m_Camera.GetFarClip());
        else
            MotionBlur::RenderObjectBlur(gfxContext, g_VelocityBuffer);
    }

    const uint64_t sceneRenderFence = gfxContext.Finish();
    TextureStreaming::CommitSceneStreamingFrame(sceneRenderFence);
    Reconstruction::Render();
    Reconstruction::CaptureDiagnostics(m_Camera.GetNearClip(), m_Camera.GetFarClip());
    ModelInstanceManager::CommitRenderedTransforms();
    TemporalEffects::CommitFrame();
    m_PreviousView = viewConstants;
    m_PrevCamera = m_Camera;
    m_HasPreviousFrame = true;

    if (!m_AutoDumpGpuMemPath.empty())
    {
        if (m_AutoDumpGpuMemDelayFrames > 0)
        {
            --m_AutoDumpGpuMemDelayFrames;
        }
        else
        {
            ExecuteGpuMemoryDump(std::filesystem::path(m_AutoDumpGpuMemPath));
            m_AutoDumpGpuMemPath.clear();
        }
    }
}

void SceneViewer::RenderUI( GraphicsContext& context )
{
    Reconstruction::PresentDiagnostics(context, GetFrameColor());

    if (s_DisplayStreamingStats && !m_ShowLoadingUI)
    {
        const auto now = std::chrono::steady_clock::now();
        if (!m_HasGpuMemSnapshot || (now - m_LastGpuMemSnapshotTime) >= std::chrono::milliseconds(250))
        {
            if (!m_HasGpuMemSnapshot)
                Graphics::QueryVideoMemoryInfo(m_CachedVideoMemInfo);
            GpuMemory::GetMemorySnapshot(m_CachedGpuMemSnapshot);
            m_CachedVideoMemInfo.Budget = m_CachedGpuMemSnapshot.Budget.LocalBudgetBytes;
            m_CachedVideoMemInfo.CurrentUsage = m_CachedGpuMemSnapshot.Budget.LocalUsageBytes;
            m_CachedVideoMemPressure = Graphics::EvaluateVideoMemoryPressure(m_CachedVideoMemInfo);
            m_LastGpuMemSnapshotTime = now;
            m_HasGpuMemSnapshot = true;
        }
        const Graphics::VideoMemoryInfo& memInfo = m_CachedVideoMemInfo;
        const Graphics::VideoMemoryPressure pressure = m_CachedVideoMemPressure;
        const GpuMemory::MemorySnapshot& gpuMem = m_CachedGpuMemSnapshot;
        const auto vg = GeometryStreaming::GetStats();
        const auto vt = TextureStreaming::GetStats();

        const uint64_t usedMiB = memInfo.CurrentUsage >> 20;
        const uint64_t budgetMiB = memInfo.Budget >> 20;
        const uint32_t pct = (memInfo.Budget > 0u)
            ? static_cast<uint32_t>((static_cast<double>(memInfo.CurrentUsage) * 100.0) / static_cast<double>(memInfo.Budget) + 0.5)
            : 0u;

        const uint64_t dmaAllocMiB = gpuMem.Budget.LocalStats.AllocationBytes >> 20;
        const uint64_t dmaBlockMiB = gpuMem.Budget.LocalStats.BlockBytes >> 20;
        const double unusedPct = (gpuMem.Budget.LocalStats.BlockBytes > 0ull)
            ? (static_cast<double>(gpuMem.Budget.LocalStats.BlockBytes - gpuMem.Budget.LocalStats.AllocationBytes) * 100.0 /
               static_cast<double>(gpuMem.Budget.LocalStats.BlockBytes))
            : 0.0;
        const uint64_t extVramBytes = (gpuMem.Budget.LocalUsageBytes > gpuMem.Budget.LocalStats.BlockBytes)
            ? (gpuMem.Budget.LocalUsageBytes - gpuMem.Budget.LocalStats.BlockBytes)
            : 0ull;

        const char* pressureBadge = "[Ample]";
        ImVec4 pressureColor(0.35f, 0.90f, 0.45f, 1.0f);
        if (pressure == Graphics::VideoMemoryPressure::Tight)
        {
            pressureBadge = "[Tight]";
            pressureColor = ImVec4(0.95f, 0.80f, 0.25f, 1.0f);
        }
        else if (pressure == Graphics::VideoMemoryPressure::OverBudget)
        {
            pressureBadge = "[OverBudget]";
            pressureColor = ImVec4(0.95f, 0.30f, 0.30f, 1.0f);
        }

        const ImVec4 mutedColor(0.65f, 0.69f, 0.75f, 1.0f);
        const ImVec4 warnColor(0.95f, 0.80f, 0.25f, 1.0f);
        const ImVec4 highOccColor(0.95f, 0.55f, 0.25f, 1.0f);
        const ImVec4 alertColor(0.95f, 0.35f, 0.30f, 1.0f);
        const ImVec4 activeIoColor(0.45f, 0.85f, 1.00f, 1.0f);

        struct VramSegment
        {
            const char* Label;
            uint64_t Bytes;
            ImU32 Color;
        };
        constexpr size_t kSegmentCount = 6;
        const VramSegment segments[kSegmentCount] =
        {
            { "VT",        gpuMem.VtPhysicalTilePool.BlockBytes, IM_COL32( 78, 154, 241, 235) },
            { "VT Tail",   gpuMem.VtResidentTails.BlockBytes,    IM_COL32( 62, 198, 212, 235) },
            { "VG",        gpuMem.VgGeometryChunks.BlockBytes,   IM_COL32( 86, 196, 120, 235) },
            { "RT",        gpuMem.RenderTargets.BlockBytes,      IM_COL32(168, 122, 232, 235) },
            { "General",   gpuMem.StaticDefault.BlockBytes,      IM_COL32(150, 160, 174, 225) },
            { "Untracked", extVramBytes,                         IM_COL32(235, 148,  68, 235) },
        };
        uint64_t segmentTotalBytes = 0ull;
        for (const VramSegment& seg : segments)
            segmentTotalBytes += seg.Bytes;

        const float lineHeight = ImGui::GetTextLineHeight();
        const float swatchSize = std::max(7.0f, std::round(lineHeight * 0.55f));
        const float dotRadius = std::max(3.0f, std::round(lineHeight * 0.24f));
        const float colSystemWidth = std::max(
            ImGui::CalcTextSize("System").x,
            dotRadius * 2.0f + 5.0f + ImGui::CalcTextSize("VG").x) + 4.0f;
        const float colMemWidth = std::max(ImGui::CalcTextSize("Mem").x, ImGui::CalcTextSize("99999 MiB").x);
        const float colIoWidth = std::max(ImGui::CalcTextSize("IO").x, ImGui::CalcTextSize("9999").x) + 8.0f;
        const float colAdaptiveWidth = std::max(ImGui::CalcTextSize("Adaptive").x, ImGui::CalcTextSize("Mip +4.00 (MAX)").x) + 4.0f;
        const float colPoolUsageMinWidth = std::max(ImGui::CalcTextSize("Pool Usage").x, ImGui::CalcTextSize("99999 / 99999 (100%)").x);
        constexpr float kCellPadX = 6.0f;

        const float legendEstimateWidth =
            ImGui::CalcTextSize("VT99999VTTail999VG9999RT9999General9999Untracked9999").x +
            ImGui::CalcTextSize(" ").x +
            static_cast<float>(kSegmentCount) * (swatchSize + 4.0f + 6.0f) +
            static_cast<float>(kSegmentCount - 1) * 12.0f;
        const float tableEstimateWidth =
            colSystemWidth + colPoolUsageMinWidth + colMemWidth + colIoWidth + colAdaptiveWidth +
            4.0f * (kCellPadX * 2.0f);
        const float minHudWidth = std::max(legendEstimateWidth, tableEstimateWidth) + ImGui::GetStyle().WindowPadding.x * 2.0f;

        const float frameRateBottom = 10.0f + lineHeight + ImGui::GetStyle().WindowPadding.y * 2.0f + 6.0f;
        ImGui::SetNextWindowPos(ImVec2(10.0f, frameRateBottom), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSizeConstraints(ImVec2(minHudWidth, 0.0f), ImVec2(FLT_MAX, FLT_MAX));
        ImGui::SetNextWindowBgAlpha(0.45f);
        const ImGuiWindowFlags hudFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
        if (ImGui::Begin("Streaming Stats", nullptr, hudFlags))
        {
            // Row 1: Overall VRAM usage and pressure badge
            ImGui::TextColored(mutedColor, "VRAM");
            ImGui::SameLine(0.0f, 8.0f);
            ImGui::Text("%llu / %llu MiB (%u%%)", usedMiB, budgetMiB, pct);
            const float badgeWidth = ImGui::CalcTextSize(pressureBadge).x;
            ImGui::SameLine();
            const float availAfterHeader = ImGui::GetContentRegionAvail().x;
            if (availAfterHeader > badgeWidth)
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (availAfterHeader - badgeWidth));
            ImGui::TextColored(pressureColor, "%s", pressureBadge);

            // Row 2: Stacked VRAM breakdown bar
            const float barWidth = std::max(ImGui::GetContentRegionAvail().x, 120.0f);
            const float barHeight = std::max(8.0f, std::round(lineHeight * 0.65f));
            const ImVec2 barMin = ImGui::GetCursorScreenPos();
            const ImVec2 barMax(barMin.x + barWidth, barMin.y + barHeight);
            ImDrawList* hudDrawList = ImGui::GetWindowDrawList();
            hudDrawList->AddRectFilled(barMin, barMax, IM_COL32(255, 255, 255, 26), 2.0f);

            const uint64_t barScaleBytes = std::max(memInfo.Budget, segmentTotalBytes);
            if (barScaleBytes > 0ull)
            {
                float cursorX = barMin.x;
                for (const VramSegment& seg : segments)
                {
                    if (seg.Bytes == 0ull)
                        continue;
                    const float segWidth = static_cast<float>(
                        (static_cast<double>(seg.Bytes) / static_cast<double>(barScaleBytes)) * static_cast<double>(barWidth));
                    const float nextX = std::min(barMax.x, cursorX + segWidth);
                    if (nextX > cursorX + 0.5f)
                    {
                        hudDrawList->AddRectFilled(ImVec2(cursorX, barMin.y), ImVec2(nextX, barMax.y), seg.Color);
                        cursorX = nextX;
                    }
                }
                if (memInfo.Budget > 0ull && segmentTotalBytes > memInfo.Budget)
                {
                    const float budgetX = barMin.x + static_cast<float>(
                        (static_cast<double>(memInfo.Budget) / static_cast<double>(barScaleBytes)) * static_cast<double>(barWidth));
                    hudDrawList->AddLine(
                        ImVec2(budgetX, barMin.y - 1.0f),
                        ImVec2(budgetX, barMax.y + 1.0f),
                        IM_COL32(255, 255, 255, 230), 2.0f);
                }
            }
            hudDrawList->AddRect(barMin, barMax, IM_COL32(255, 255, 255, 48), 2.0f);
            ImGui::Dummy(ImVec2(barWidth, barHeight));
            if (ImGui::BeginItemTooltip())
            {
                if (memInfo.DedicatedVideoMemory > 0ull)
                    ImGui::Text("Dedicated GPU VRAM: %llu MiB (OS Budget: %llu MiB)", memInfo.DedicatedVideoMemory >> 20, budgetMiB);
                ImGui::Text("D3D12MA Local: %llu / %llu MiB (unused %.1f%%, %u blks, %u allocs)",
                    dmaAllocMiB, dmaBlockMiB, unusedPct,
                    gpuMem.Budget.LocalStats.BlockCount, gpuMem.Budget.LocalStats.AllocationCount);
                ImGui::Text("RT: %llu/%llu | VT Tail: %llu/%llu | General: %llu/%llu MiB",
                    gpuMem.RenderTargets.AllocationBytes >> 20, gpuMem.RenderTargets.BlockBytes >> 20,
                    gpuMem.VtResidentTails.AllocationBytes >> 20, gpuMem.VtResidentTails.BlockBytes >> 20,
                    gpuMem.StaticDefault.AllocationBytes >> 20, gpuMem.StaticDefault.BlockBytes >> 20);
                ImGui::Text("Staging (SysRAM): %llu / %llu MiB | Freeing: %u VT tiles, %u VG chunks",
                    gpuMem.Staging.AllocationBytes >> 20, gpuMem.Staging.BlockBytes >> 20,
                    vt.FreeingTiles, vg.FreeingChunks);
                ImGui::EndTooltip();
            }

            // Row 3: Compact color-matched legend (fixed order)
            for (size_t i = 0; i < kSegmentCount; ++i)
            {
                if (i > 0)
                    ImGui::SameLine(0.0f, 12.0f);
                const VramSegment& seg = segments[i];
                const uint64_t segMiB = seg.Bytes >> 20;
                const ImVec2 swatchPos = ImGui::GetCursorScreenPos();
                const float swatchY = swatchPos.y + (lineHeight - swatchSize) * 0.5f;
                hudDrawList->AddRectFilled(
                    ImVec2(swatchPos.x, swatchY),
                    ImVec2(swatchPos.x + swatchSize, swatchY + swatchSize),
                    seg.Color, 1.5f);
                ImGui::Dummy(ImVec2(swatchSize, lineHeight));
                ImGui::SameLine(0.0f, 4.0f);
                ImGui::TextColored(mutedColor, "%s", seg.Label);
                ImGui::SameLine(0.0f, 6.0f);
                if (segMiB == 0ull)
                    ImGui::TextColored(mutedColor, "0");
                else
                    ImGui::Text("%llu", segMiB);
            }

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            // Rows 4-6: Streaming systems table
            ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(kCellPadX, 2.0f));
            const ImGuiTableFlags tableFlags =
                ImGuiTableFlags_SizingFixedFit |
                ImGuiTableFlags_NoBordersInBody |
                ImGuiTableFlags_NoPadOuterX;
            if (ImGui::BeginTable("##StreamingSystems", 5, tableFlags, ImVec2(barWidth, 0.0f)))
            {
                ImGui::TableSetupColumn("System",     ImGuiTableColumnFlags_WidthFixed, colSystemWidth);
                ImGui::TableSetupColumn("Pool Usage", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("Mem",        ImGuiTableColumnFlags_WidthFixed, colMemWidth);
                ImGui::TableSetupColumn("IO",         ImGuiTableColumnFlags_WidthFixed, colIoWidth);
                ImGui::TableSetupColumn("Adaptive",   ImGuiTableColumnFlags_WidthFixed, colAdaptiveWidth);

                const ImVec4 textColor = ImGui::GetStyleColorVec4(ImGuiCol_Text);
                auto drawRightAligned = [](const ImVec4& color, const char* text)
                {
                    const float textWidth = ImGui::CalcTextSize(text).x;
                    const float avail = ImGui::GetContentRegionAvail().x;
                    if (avail > textWidth)
                        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail - textWidth));
                    ImGui::TextColored(color, "%s", text);
                };

                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextColored(mutedColor, "System");
                ImGui::TableSetColumnIndex(1);
                ImGui::TextColored(mutedColor, "Pool Usage");
                ImGui::TableSetColumnIndex(2);
                drawRightAligned(mutedColor, "Mem");
                ImGui::TableSetColumnIndex(3);
                drawRightAligned(mutedColor, "IO");
                ImGui::TableSetColumnIndex(4);
                drawRightAligned(mutedColor, "Adaptive");

                auto drawSystemDot = [&](ImU32 color, const char* name)
                {
                    const ImVec2 dotPos = ImGui::GetCursorScreenPos();
                    hudDrawList->AddCircleFilled(
                        ImVec2(dotPos.x + dotRadius, dotPos.y + lineHeight * 0.5f),
                        dotRadius, color);
                    ImGui::Dummy(ImVec2(dotRadius * 2.0f, lineHeight));
                    ImGui::SameLine(0.0f, 5.0f);
                    ImGui::TextUnformatted(name);
                };

                auto occupancyColor = [&](uint32_t occPct) -> const ImVec4&
                {
                    if (occPct >= 98u)
                        return highOccColor;
                    if (occPct >= 90u)
                        return warnColor;
                    return textColor;
                };

                char cellBuf[64];

                // VT Row
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                drawSystemDot(segments[0].Color, "VT");
                if (vt.Initialized)
                {
                    const uint32_t vtOccPct = (vt.CapacityTiles > 0u)
                        ? static_cast<uint32_t>((static_cast<double>(vt.ResidentTiles) * 100.0) / static_cast<double>(vt.CapacityTiles) + 0.5)
                        : 0u;
                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextColored(occupancyColor(vtOccPct), "%u / %u (%u%%)", vt.ResidentTiles, vt.CapacityTiles, vtOccPct);

                    ImGui::TableSetColumnIndex(2);
                    snprintf(cellBuf, sizeof(cellBuf), "%llu MiB", vt.PoolBytes >> 20);
                    drawRightAligned(textColor, cellBuf);

                    ImGui::TableSetColumnIndex(3);
                    snprintf(cellBuf, sizeof(cellBuf), "%u", vt.PendingIoTiles);
                    drawRightAligned(vt.PendingIoTiles > 0u ? activeIoColor : mutedColor, cellBuf);

                    ImGui::TableSetColumnIndex(4);
                    if (vt.AdaptiveMipBias >= 3.99f)
                    {
                        snprintf(cellBuf, sizeof(cellBuf), "Mip +%.2f (MAX)", vt.AdaptiveMipBias);
                        drawRightAligned(alertColor, cellBuf);
                    }
                    else if (vt.AdaptiveMipBias > 0.005f)
                    {
                        snprintf(cellBuf, sizeof(cellBuf), "Mip +%.2f", vt.AdaptiveMipBias);
                        drawRightAligned(warnColor, cellBuf);
                    }
                    else
                    {
                        drawRightAligned(mutedColor, "Mip +0.00");
                    }
                }
                else
                {
                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextColored(mutedColor, "inactive");
                }

                // VG Row
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                drawSystemDot(segments[2].Color, "VG");
                const uint32_t vgOccPct = (vg.CapacitySlots > 0u)
                    ? static_cast<uint32_t>((static_cast<double>(vg.ResidentSlots) * 100.0) / static_cast<double>(vg.CapacitySlots) + 0.5)
                    : 0u;
                ImGui::TableSetColumnIndex(1);
                ImGui::TextColored(occupancyColor(vgOccPct), "%u / %u (%u%%)", vg.ResidentSlots, vg.CapacitySlots, vgOccPct);

                ImGui::TableSetColumnIndex(2);
                snprintf(cellBuf, sizeof(cellBuf), "%llu MiB", vg.AllocatedBytes >> 20);
                drawRightAligned(textColor, cellBuf);

                ImGui::TableSetColumnIndex(3);
                snprintf(cellBuf, sizeof(cellBuf), "%u", vg.PendingIoPages);
                drawRightAligned(vg.PendingIoPages > 0u ? activeIoColor : mutedColor, cellBuf);

                ImGui::TableSetColumnIndex(4);
                if (vg.AdaptiveLodScale >= 63.9f)
                {
                    snprintf(cellBuf, sizeof(cellBuf), "LOD %.1fx (MAX)", vg.AdaptiveLodScale);
                    drawRightAligned(alertColor, cellBuf);
                }
                else if (vg.AdaptiveLodScale > 1.005f)
                {
                    snprintf(cellBuf, sizeof(cellBuf), "LOD %.2fx", vg.AdaptiveLodScale);
                    drawRightAligned(warnColor, cellBuf);
                }
                else
                {
                    drawRightAligned(mutedColor, "LOD 1.00x");
                }

                ImGui::EndTable();
            }
            ImGui::PopStyleVar();
        }
        ImGui::End();
    }

    if (!m_ShowLoadingUI)
        return;

    ImGuiIO& io = ImGui::GetIO();
    const char* text = "Loading model...";
    const ImVec2 textSize = ImGui::CalcTextSize(text);
    const ImVec2 padding(24.0f, 16.0f);
    const ImVec2 windowSize(textSize.x + padding.x * 2.0f, textSize.y + padding.y * 2.0f);
    const ImVec2 windowPos((io.DisplaySize.x - windowSize.x) * 0.5f, (io.DisplaySize.y - windowSize.y) * 0.5f);

    ImDrawList* drawList = ImGui::GetBackgroundDrawList();
    drawList->AddRectFilled(ImVec2(0.0f, 0.0f), io.DisplaySize, IM_COL32(0, 0, 0, 120));

    ImGui::SetNextWindowPos(windowPos, ImGuiCond_Always);
    ImGui::SetNextWindowSize(windowSize, ImGuiCond_Always);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav |
        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing;
    if (ImGui::Begin("Loading##SceneViewer", nullptr, flags))
    {
        ImGui::SetCursorPos(ImVec2(padding.x, padding.y));
        ImGui::TextUnformatted(text);
    }
    ImGui::End();
}
