#include "pch.h"
#include "Amdxc64_Hooks.h"

#include <fsr4/FSR4DriverProviderDx12.h>
#include <ffx_antilag2_dx12.h>
#include <proxies/KernelBase_Proxy.h>
#include <proxies/Ntdll_Proxy.h>
#include <low_latency/input/input_antilag2.h>
#include <hooks/FG_Hooks.h>
#include <menu/menu_common.h>
#include <detours/detours.h>
#include <mutex>
#include <misc/IdentifyGpu.h>

#pragma endregion

// The hooked amdxc64 is the first one loaded, with two GPUs of a vendor it can belong to the other driver package.
// A device only works with the extension of its own driver, which is loaded by d3d12 from its driver package
static PFN_AmdExtD3DCreateInterface CreateInterfaceOf(IUnknown* pOuter)
{
    ID3D12Device* device = nullptr;
    if (pOuter == nullptr || FAILED(pOuter->QueryInterface(IID_PPV_ARGS(&device))))
        return Amdxc64Hooks::o_AmdExtD3DCreateInterface;

    auto luid = device->GetAdapterLuid();
    device->Release();

    std::filesystem::path store;
    for (const auto& gpu : IdentifyGpu::getAllGpus())
    {
        if (IsEqualLUID(gpu.luid, luid))
            store = gpu.driverStore;
    }

    if (store.empty())
        return Amdxc64Hooks::o_AmdExtD3DCreateInterface;

    auto module = KernelBaseProxy::GetModuleHandleW_()((store / L"amdxc64.dll").c_str());

    // The export of the hooked module would call the hook again
    if (module == nullptr || module == Amdxc64Hooks::moduleAmdxc64)
        return Amdxc64Hooks::o_AmdExtD3DCreateInterface;

    auto createInterface = reinterpret_cast<PFN_AmdExtD3DCreateInterface>(
        KernelBaseProxy::GetProcAddress_()(module, "AmdExtD3DCreateInterface"));

    if (createInterface == nullptr)
        return Amdxc64Hooks::o_AmdExtD3DCreateInterface;

    static std::once_flag logOnce;
    std::call_once(logOnce, [&] { LOG_INFO(L"Using amdxc64 of the device's driver: {}", store.wstring()); });

    return createInterface;
}

HRESULT Amdxc64Hooks::CreateFlipMeter(ID3D12Device* device, IUnknown* swapChain, IAmdExtFlipMeter** flipMeter)
{
    *flipMeter = nullptr;

    auto createInterface = CreateInterfaceOf(device);
    if (createInterface == nullptr)
        return E_NOINTERFACE;

    IAmdExtD3DFactory* factory = nullptr;
    auto result = createInterface(device, __uuidof(IAmdExtD3DFactory), (void**) &factory);
    if (FAILED(result))
        return result;

    result = factory->CreateInterface(swapChain, __uuidof(IAmdExtFlipMeter), (void**) flipMeter);
    factory->Release();

    return result;
}

struct AmdExtD3DFactory : public IAmdExtD3DFactory
{
    IAmdExtD3DFactory* real = nullptr;
    std::atomic<ULONG> refCount = 1;

    bool linux = false;
    FSR4Support fsr4Support {};
    FSR4Support realFsr4Support {};
    bool fsr4ForcedSupport = false;

    HRESULT STDMETHODCALLTYPE CreateInterface(IUnknown* pOuter, REFIID riid, void** ppvObject) override
    {
        if (riid == __uuidof(IAmdExtD3DShaderIntrinsics))
        {
            // The driver makes a new object for each request, the caller owns it and releases it
            if (!linux && real != nullptr && SUCCEEDED(real->CreateInterface(pOuter, riid, ppvObject)) &&
                *ppvObject != nullptr)
            {
                LOG_INFO("IAmdExtD3DShaderIntrinsics queried, returning the one from the driver");
                return S_OK;
            }

            if (Amdxc64Hooks::amdExtD3DShaderIntrinsics == nullptr)
                Amdxc64Hooks::amdExtD3DShaderIntrinsics = new AmdExtD3DShaderIntrinsics();

            *ppvObject = Amdxc64Hooks::amdExtD3DShaderIntrinsics;

            LOG_INFO("Custom IAmdExtD3DShaderIntrinsics queried, returning custom AmdExtD3DShaderIntrinsics");

            return S_OK;
        }
        // TODO: Implementation too incomplete to always enable it
        else if (riid == __uuidof(IAmdExtD3DDevice8) && (linux || fsr4ForcedSupport))
        {
            if (Amdxc64Hooks::amdExtD3DDevice8 == nullptr)
            {
                Amdxc64Hooks::amdExtD3DDevice8 = new AmdExtD3DDevice8();
                Amdxc64Hooks::amdExtD3DDevice8->fsr4Support = fsr4Support;
                Amdxc64Hooks::amdExtD3DDevice8->realFsr4Support = realFsr4Support;
            }

            *ppvObject = Amdxc64Hooks::amdExtD3DDevice8;

            LOG_INFO("Custom IAmdExtD3DDevice8 queried, returning custom AmdExtD3DDevice8");

            return S_OK;
        }
        else if (real != nullptr)
        {
            return real->CreateInterface(pOuter, riid, ppvObject);
        }

        return E_NOINTERFACE;
    }

    HRESULT __stdcall QueryInterface(REFIID riid, void** ppvObject) override
    {
        if (ppvObject == nullptr)
            return E_POINTER;

        if (riid == __uuidof(IUnknown) || riid == __uuidof(IAmdExtD3DFactory))
        {
            AddRef();
            *ppvObject = this;
            return S_OK;
        }

        if (real != nullptr)
            return real->QueryInterface(riid, ppvObject);

        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }
    ULONG __stdcall AddRef(void) override { return ++refCount; }
    ULONG __stdcall Release(void) override
    {
        auto result = --refCount;

        if (result == 0)
        {
            if (real != nullptr)
                real->Release();

            delete this;
        }

        return result;
    }
};

void Amdxc64Hooks::Init()
{
    if (o_AmdExtD3DCreateInterface != nullptr)
        return;

    LOG_DEBUG("");

    moduleAmdxc64 = KernelBaseProxy::GetModuleHandleW_()(L"amdxc64.dll");

    if (moduleAmdxc64 == nullptr && !Config::Instance()->Fsr4DoNotLoadAmdxc64.value_or_default())
        moduleAmdxc64 = NtdllProxy::LoadLibraryExW_Ldr(L"amdxc64.dll", NULL, 0);

    if (moduleAmdxc64 != nullptr)
    {
        // Pin the dll so that our hooks stay valid, mainly for Linux
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, L"amdxc64.dll", &moduleAmdxc64);

        wchar_t amdxc64Path[MAX_PATH] {};
        GetModuleFileNameW(moduleAmdxc64, amdxc64Path, MAX_PATH);
        LOG_INFO(L"amdxc64.dll loaded from {}", amdxc64Path);

        static std::mutex initMutex;
        std::scoped_lock lock(initMutex);

        if (o_AmdExtD3DCreateInterface != nullptr)
            return;

        o_AmdExtD3DCreateInterface = (PFN_AmdExtD3DCreateInterface) KernelBaseProxy::GetProcAddress_()(
            moduleAmdxc64, "AmdExtD3DCreateInterface");

        if (o_AmdExtD3DCreateInterface != nullptr)
        {
            LOG_DEBUG("Hooking AmdExtD3DCreateInterface");
            DetourTransactionBegin();
            DetourUpdateThread(GetCurrentThread());
            DetourAttach(&(PVOID&) o_AmdExtD3DCreateInterface, hkAmdExtD3DCreateInterface);

            auto detourResult = DetourTransactionCommit();
            if (detourResult != NO_ERROR)
            {
                LOG_ERROR("Failed to attach detour: {:X}", detourResult);
                o_AmdExtD3DCreateInterface = nullptr;
            }
        }
    }
    else
    {
        LOG_INFO("Failed to load amdxc64.dll");
    }
}

HRESULT STDMETHODCALLTYPE Amdxc64Hooks::hkAmdExtD3DCreateInterface(IUnknown* pOuter, REFIID riid, void** ppvObject)
{
    // We need to know D3D12 capabilities by now, one of them being FSR 4
    IdentifyGpu::updateD3d12Capabilities();

    const auto primaryGpu = IdentifyGpu::getPrimaryGpu();
    const bool runFsr4Upgrade = primaryGpu.fsr4Support != FSR4Support::None;

    // Proton bleeding edge ships amdxc64 that is missing some required functions
    if (runFsr4Upgrade && riid == __uuidof(IAmdExtD3DFactory))
    {
        // Required for the custom AmdExtFfxApi, lack of it triggers visual glitches
        auto factory = new AmdExtD3DFactory();
        factory->linux = State::Instance().isRunningOnLinux;
        factory->fsr4Support = primaryGpu.fsr4Support;
        factory->realFsr4Support = primaryGpu.realFsr4Support;
        factory->fsr4ForcedSupport = primaryGpu.fsr4ForcedSupport;

        if (o_AmdExtD3DCreateInterface != nullptr &&
            FAILED(CreateInterfaceOf(pOuter)(pOuter, riid, (void**) &factory->real)))
        {
            factory->real = nullptr;
        }

        if (factory->real != nullptr)
            HookFactory(factory->real);

        LOG_INFO("IAmdExtD3DFactory queried, returning custom AmdExtD3DFactory: {:X}, real: {:X}", (size_t) factory,
                 (size_t) factory->real);

        *ppvObject = factory;

        return S_OK;
    }

    else if (runFsr4Upgrade && riid == __uuidof(IAmdExtFfxApi))
    {
        if (amdExtFfxApi == nullptr)
        {
            amdExtFfxApi = new AmdExtFfxApi();
            amdExtFfxApi->realFsr4Support = primaryGpu.realFsr4Support;
        }

        // Return custom one
        *ppvObject = amdExtFfxApi;

        LOG_INFO("IAmdExtFfxApi queried, returning custom AmdExtFfxApi");

        return S_OK;
    }

    else if (riid == IID_IAmdExtAntiLagApi && giveGameAl2Proxy)
    {
        if (amdExtAntiLagApi == nullptr)
            amdExtAntiLagApi = new AmdExtAntiLagApi();

        // The game's device, AL2 is initialized before the swapchain sets currentD3D12Device
        if (pOuter != nullptr)
        {
            ID3D12Device* device = nullptr;
            if (SUCCEEDED(pOuter->QueryInterface(IID_PPV_ARGS(&device))) && device != nullptr)
            {
                amdExtAntiLagApi->device = device;
                device->Release();
            }
        }

        // Return custom one
        *ppvObject = amdExtAntiLagApi;

        LOG_INFO("Providing the game with AL2 proxy, AL2 inputs should be avaliable");

        return S_OK;
    }

    else if (o_AmdExtD3DCreateInterface != nullptr)
    {
        auto result = CreateInterfaceOf(pOuter)(pOuter, riid, ppvObject);

        // The FSR 4 support checks of the FFX SDK and the driver rely on these
        if (FAILED(result))
        {
            wchar_t iid[40] {};
            StringFromGUID2(riid, iid, 40);
            LOG_WARN(L"AmdExtD3DCreateInterface {} failed: {:X}", iid, (UINT) result);
        }

        if (SUCCEEDED(result) && riid == __uuidof(IAmdExtD3DFactory) && *ppvObject != nullptr)
            HookFactory((IAmdExtD3DFactory*) *ppvObject);

        return result;
    }

    return E_NOINTERFACE;
}

void Amdxc64Hooks::HookFactory(IAmdExtD3DFactory* factory)
{
    static std::mutex installMutex;
    std::scoped_lock lock(installMutex);

    if (o_FactoryCreateInterface != nullptr)
        return;

    auto vtable = *(void***) factory;
    o_FactoryCreateInterface = (PFN_AmdExtD3DFactory_CreateInterface) vtable[3];

    LOG_DEBUG("Hooking IAmdExtD3DFactory::CreateInterface");
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(&(PVOID&) o_FactoryCreateInterface, hkFactoryCreateInterface);

    auto detourResult = DetourTransactionCommit();
    if (detourResult != NO_ERROR)
    {
        LOG_ERROR("Failed to attach detour: {:X}", detourResult);
        o_FactoryCreateInterface = nullptr;
    }
}

void Amdxc64Hooks::HookFlipMeter(IAmdExtFlipMeter* flipMeter)
{
    static std::mutex installMutex;
    std::scoped_lock lock(installMutex);

    if (o_FlipMeterSetConfig != nullptr)
        return;

    auto vtable = *(void***) flipMeter;
    o_FlipMeterRelease = (PFN_AmdExtFlipMeter_Release) vtable[2];
    o_FlipMeterSetConfig = (PFN_AmdExtFlipMeter_Config) vtable[4];
    o_FlipMeterGetConfig = (PFN_AmdExtFlipMeter_Config) vtable[5];

    LOG_DEBUG("Hooking IAmdExtFlipMeter");
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(&(PVOID&) o_FlipMeterRelease, hkFlipMeterRelease);
    DetourAttach(&(PVOID&) o_FlipMeterSetConfig, hkFlipMeterSetConfig);
    DetourAttach(&(PVOID&) o_FlipMeterGetConfig, hkFlipMeterGetConfig);

    auto detourResult = DetourTransactionCommit();
    if (detourResult != NO_ERROR)
    {
        LOG_ERROR("Failed to attach detour: {:X}", detourResult);
        o_FlipMeterRelease = nullptr;
        o_FlipMeterSetConfig = nullptr;
        o_FlipMeterGetConfig = nullptr;
    }
}

HRESULT Amdxc64Hooks::SetFlipMeterConfig(IAmdExtFlipMeter* flipMeter, const AmdExtFlipMeterConfig& requested,
                                         AmdExtFlipMeterConfig* applied)
{
    // Modify a copy so FSR keeps its requested state and doesn't try to re-apply it
    auto config = requested;
    if (Config::Instance()->FSRFGDisableFlipMetering.value_or_default())
        config.mode = 0;

    auto result = o_FlipMeterSetConfig(flipMeter, &config);

    LOG_INFO("Flip meter requested mode: {}, applied mode: {}, generated frames: {}, flags: {:X}, pacer: {}, "
             "status: {}, result: {:X}",
             requested.mode, config.mode, config.generatedFrames, config.flags, config.pacerType, config.status,
             (UINT) result);

    if (applied != nullptr)
        *applied = config;

    if (SUCCEEDED(result))
        State::Instance().amdFlipMeterMode = config.mode;

    return result;
}

void Amdxc64Hooks::ApplyFlipMeterOverride()
{
    std::scoped_lock lock(flipMeterMutex);

    if (flipMeter != nullptr && flipMeterRequested.has_value() && o_FlipMeterSetConfig != nullptr)
        SetFlipMeterConfig(flipMeter, flipMeterRequested.value());
}

void Amdxc64Hooks::HookFlipMeterSwapchain(IDXGISwapChain* swapchain)
{
    static std::mutex installMutex;
    std::scoped_lock lock(installMutex);

    if (swapchain == nullptr)
        return;

    auto vtable = *(void***) swapchain;
    if (vtable == nullptr)
        return;

    // Patch the swapchain's COM vtable slots rather than detouring dxgi!CDXGISwapChain::Present*,
    // because RTSSHooks64 unhooks/rehooks dxgi code bytes each frame and can wipe inline detours.
    if (vtable[8] != (void*) hkFlipMeterSCPresent)
    {
        o_FlipMeterSCPresent = (PFN_FlipMeterSCPresent) vtable[8];
        DWORD oldProtect = 0;
        if (VirtualProtect(&vtable[8], sizeof(void*), PAGE_READWRITE, &oldProtect))
        {
            vtable[8] = (void*) hkFlipMeterSCPresent;
            VirtualProtect(&vtable[8], sizeof(void*), oldProtect, &oldProtect);
        }
        else
        {
            LOG_ERROR("Failed to unprotect flip meter swapchain Present slot: {:X}", GetLastError());
            o_FlipMeterSCPresent = nullptr;
        }
    }

    if (vtable[22] != (void*) hkFlipMeterSCPresent1)
    {
        o_FlipMeterSCPresent1 = (PFN_FlipMeterSCPresent1) vtable[22];
        DWORD oldProtect = 0;
        if (VirtualProtect(&vtable[22], sizeof(void*), PAGE_READWRITE, &oldProtect))
        {
            vtable[22] = (void*) hkFlipMeterSCPresent1;
            VirtualProtect(&vtable[22], sizeof(void*), oldProtect, &oldProtect);
        }
        else
        {
            LOG_ERROR("Failed to unprotect flip meter swapchain Present1 slot: {:X}", GetLastError());
            o_FlipMeterSCPresent1 = nullptr;
        }
    }

    LOG_INFO("Hooked flip meter swapchain {:X}: vtable {:X}, Present {:X}, Present1 {:X}", (size_t) swapchain,
             (size_t) vtable, (size_t) o_FlipMeterSCPresent, (size_t) o_FlipMeterSCPresent1);
}

static thread_local bool _inFlipMeterPresent = false;

HRESULT STDMETHODCALLTYPE Amdxc64Hooks::hkFlipMeterSCPresent(IDXGISwapChain* This, UINT SyncInterval, UINT Flags)
{
    if (!_inFlipMeterPresent && This != nullptr && This == flipMeterSwapchain.load(std::memory_order_acquire) &&
        (Flags & DXGI_PRESENT_TEST) == 0 && State::Instance().swapchainInteropApi == SwapchainInteropApi::Dx11wDx12 &&
        !FGHooks::HasFGPresentQueue())
    {
        static std::atomic<bool> loggedFirst { false };
        if (!loggedFirst.exchange(true, std::memory_order_relaxed))
            LOG_INFO("Flip meter swapchain Present active on {:X}", (size_t) This);

        _inFlipMeterPresent = true;
        MenuCommon::FGOutputPresent();
        const HRESULT result = o_FlipMeterSCPresent(This, SyncInterval, Flags);
        _inFlipMeterPresent = false;
        return result;
    }

    return o_FlipMeterSCPresent(This, SyncInterval, Flags);
}

HRESULT STDMETHODCALLTYPE Amdxc64Hooks::hkFlipMeterSCPresent1(IDXGISwapChain1* This, UINT SyncInterval, UINT Flags,
                                                              const DXGI_PRESENT_PARAMETERS* pPresentParameters)
{
    if (!_inFlipMeterPresent && This != nullptr &&
        static_cast<IUnknown*>(This) == flipMeterSwapchain.load(std::memory_order_acquire) &&
        (Flags & DXGI_PRESENT_TEST) == 0 && State::Instance().swapchainInteropApi == SwapchainInteropApi::Dx11wDx12 &&
        !FGHooks::HasFGPresentQueue())
    {
        static std::atomic<bool> loggedFirst { false };
        if (!loggedFirst.exchange(true, std::memory_order_relaxed))
            LOG_INFO("Flip meter swapchain Present1 active on {:X}", (size_t) This);

        _inFlipMeterPresent = true;
        MenuCommon::FGOutputPresent();
        const HRESULT result = o_FlipMeterSCPresent1(This, SyncInterval, Flags, pPresentParameters);
        _inFlipMeterPresent = false;
        return result;
    }

    return o_FlipMeterSCPresent1(This, SyncInterval, Flags, pPresentParameters);
}

ULONG STDMETHODCALLTYPE Amdxc64Hooks::hkFlipMeterRelease(IAmdExtFlipMeter* This)
{
    std::scoped_lock lock(flipMeterMutex);

    auto refCount = o_FlipMeterRelease(This);
    LOG_DEBUG("IAmdExtFlipMeter {:X} refs left: {}, caller: {}", (size_t) This, refCount,
              Util::WhoIsTheCaller(_ReturnAddress()));

    if (refCount == 0 && This == flipMeter)
    {
        LOG_DEBUG("IAmdExtFlipMeter released");
        flipMeter = nullptr;
        flipMeterSwapchain.store(nullptr, std::memory_order_release);
        MenuCommon::FGOutputPresents(false);
        flipMeterRequested.reset();
        State::Instance().amdFlipMeterCreated = false;
        State::Instance().amdFlipMeterMode = 0;
    }

    return refCount;
}

HRESULT STDMETHODCALLTYPE Amdxc64Hooks::hkFactoryCreateInterface(IAmdExtD3DFactory* This, IUnknown* pOuter, REFIID riid,
                                                                 void** ppvObject)
{
    auto result = o_FactoryCreateInterface(This, pOuter, riid, ppvObject);

    if (riid == __uuidof(IAmdExtFlipMeter))
    {
        LOG_INFO("IAmdExtFlipMeter created for swapchain: {:X}, result: {:X}, caller: {}", (size_t) pOuter,
                 (UINT) result, Util::WhoIsTheCaller(_ReturnAddress()));

        if (SUCCEEDED(result) && *ppvObject != nullptr)
        {
            HookFlipMeter((IAmdExtFlipMeter*) *ppvObject);

            IDXGISwapChain* sc = nullptr;
            if (pOuter != nullptr && SUCCEEDED(pOuter->QueryInterface(IID_PPV_ARGS(&sc))) && sc != nullptr)
                sc->Release();

            {
                std::scoped_lock lock(flipMeterMutex);
                flipMeter = (IAmdExtFlipMeter*) *ppvObject;
                flipMeterSwapchain.store(sc, std::memory_order_release);
                flipMeterRequested.reset();
                State::Instance().amdFlipMeterCreated = true;
            }

            if (sc != nullptr)
                HookFlipMeterSwapchain(sc);
        }
    }

    return result;
}

HRESULT STDMETHODCALLTYPE Amdxc64Hooks::hkFlipMeterSetConfig(IAmdExtFlipMeter* This, AmdExtFlipMeterConfig* config)
{
    std::scoped_lock lock(flipMeterMutex);

    if (This == flipMeter)
        flipMeterRequested = *config;

    // What the driver writes back
    AmdExtFlipMeterConfig applied {};
    auto result = SetFlipMeterConfig(This, *config, &applied);
    config->pacerType = applied.pacerType;
    config->status = applied.status;

    return result;
}

// FSR reads the config back when SetConfig fails
HRESULT STDMETHODCALLTYPE Amdxc64Hooks::hkFlipMeterGetConfig(IAmdExtFlipMeter* This, AmdExtFlipMeterConfig* config)
{
    std::scoped_lock lock(flipMeterMutex);

    auto result = o_FlipMeterGetConfig(This, config);

    LOG_DEBUG("Flip meter mode: {}, result: {:X}", config->mode, (UINT) result);

    if (SUCCEEDED(result) && This == flipMeter)
        State::Instance().amdFlipMeterMode = config->mode;

    return result;
}
