// COM plumbing: class factory, self-registration. ASIO drivers are plain
// in-process COM servers; hosts find them via HKLM\SOFTWARE\ASIO and create
// them with CoCreateInstance, passing the driver CLSID as the IID too.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <olectl.h>  // SELFREG_E_CLASS
#include <atomic>
#include <cstdio>

#include "asio_driver.h"

std::atomic<long> g_objCount{0};
static std::atomic<long> g_lockCount{0};
static HINSTANCE g_hInst = nullptr;

static const wchar_t* kClsidStr = L"{7A5C3E10-9B4D-4C8F-A1E2-D30F5C6B7A91}";
static const wchar_t* kAsioKeyName = L"X-USB Simulator";
static const wchar_t* kDescription = L"X-USB Simulator (32ch virtual multitrack)";

// ---------------------------------------------------------------------------

class ClassFactory : public IClassFactory {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = --ref_;
        if (n == 0) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID riid,
                                             void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        XUsbSimDriver* drv = new (std::nothrow) XUsbSimDriver();
        if (!drv) return E_OUTOFMEMORY;
        HRESULT hr = drv->QueryInterface(riid, ppv);
        drv->Release();  // QueryInterface holds the surviving reference
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override {
        if (lock) g_lockCount++; else g_lockCount--;
        return S_OK;
    }

private:
    std::atomic<ULONG> ref_{1};
};

// ---------------------------------------------------------------------------

extern "C" BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_hInst = hinst;
        DisableThreadLibraryCalls(hinst);
    }
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (rclsid != CLSID_XUsbSimAsio) return CLASS_E_CLASSNOTAVAILABLE;
    ClassFactory* f = new (std::nothrow) ClassFactory();
    if (!f) return E_OUTOFMEMORY;
    HRESULT hr = f->QueryInterface(riid, ppv);
    f->Release();
    return hr;
}

STDAPI DllCanUnloadNow() {
    return (g_objCount.load() == 0 && g_lockCount.load() == 0) ? S_OK : S_FALSE;
}

// --- registration -----------------------------------------------------------

static LONG setKeyValue(HKEY root, const wchar_t* sub, const wchar_t* name,
                        const wchar_t* value) {
    HKEY k;
    LONG r = RegCreateKeyExW(root, sub, 0, nullptr, 0,
                             KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &k, nullptr);
    if (r != ERROR_SUCCESS) return r;
    r = RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)value,
                       (DWORD)(wcslen(value) + 1) * sizeof(wchar_t));
    RegCloseKey(k);
    return r;
}

STDAPI DllRegisterServer() {
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(g_hInst, path, MAX_PATH);

    wchar_t sub[256];
    // COM class
    swprintf(sub, 256, L"Software\\Classes\\CLSID\\%ls", kClsidStr);
    if (setKeyValue(HKEY_LOCAL_MACHINE, sub, nullptr, kDescription) != ERROR_SUCCESS)
        return SELFREG_E_CLASS;
    swprintf(sub, 256, L"Software\\Classes\\CLSID\\%ls\\InprocServer32", kClsidStr);
    if (setKeyValue(HKEY_LOCAL_MACHINE, sub, nullptr, path) != ERROR_SUCCESS)
        return SELFREG_E_CLASS;
    setKeyValue(HKEY_LOCAL_MACHINE, sub, L"ThreadingModel", L"Apartment");

    // ASIO driver listing
    swprintf(sub, 256, L"Software\\ASIO\\%ls", kAsioKeyName);
    if (setKeyValue(HKEY_LOCAL_MACHINE, sub, L"CLSID", kClsidStr) != ERROR_SUCCESS)
        return SELFREG_E_CLASS;
    setKeyValue(HKEY_LOCAL_MACHINE, sub, L"Description", kDescription);
    return S_OK;
}

STDAPI DllUnregisterServer() {
    wchar_t sub[256];
    swprintf(sub, 256, L"Software\\ASIO\\%ls", kAsioKeyName);
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, sub);
    swprintf(sub, 256, L"Software\\Classes\\CLSID\\%ls", kClsidStr);
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, sub);
    return S_OK;
}
