// ==WindhawkMod==
// @id              declutter-alt-tab
// @name            Declutter Alt+Tab
// @description     Minimal native-only tracer for exact Snap Group HWND-to-item mapping and read-only vector-order validation.
// @version         0.23.0
// @author          Arthur Cuesta
// @include         explorer.exe
// @architecture    x86-64
// @compilerOptions -ladvapi32 -lole32 -lruntimeobject
// @license         GPL-3.0
// ==/WindhawkMod==

// ==WindhawkModSettings==
/*
- strictCurrentRevision: true
  $name: Require Windows build 26200.8655 exactly
- diagnosticLogging: true
  $name: Enable diagnostic logging
- alternateFirstTwoForValidation: true
  $name: Alternate a read-only swap of the first two native items
  $description: Diagnostic only. Odd Alt+Tab openings are passthrough; even openings return a read-only vector with the first two items exchanged.
- maxLoggedGetterItems: 48
  $name: Maximum native items logged per opening
- maximumMappingAttempts: 3
  $name: Maximum exact HWND-to-item mapping attempts per Snap Group member
*/
// ==/WindhawkModSettings==

#include <windows.h>
#include <inspectable.h>
#include <winternl.h>
#include <winstring.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>

#include <windhawk_utils.h>

namespace {

constexpr DWORD kSupportedBuild = 26200;
constexpr DWORD kSupportedRevision = 8655;
constexpr size_t kHostDataSourceMemberOffset = 0x98;
constexpr size_t kDataSourceGetSwitchItemsVtableOffset = 0x30;
constexpr size_t kVectorViewGetAtVtableOffset = 0x30;
constexpr size_t kVectorViewGetSizeVtableOffset = 0x38;
constexpr size_t kSwitchItemGetIdVtableOffset = 0x30;
constexpr HRESULT kE_BOUNDS = static_cast<HRESULT>(0x8000000B);
constexpr ULONGLONG kMaximumAdapterAgeMs = 15000;

constexpr wchar_t kDisplayAltTabDecorated[] =
    L"?DisplayAltTab@XamlAltTabViewHost@@AEAAXXZ";
constexpr wchar_t kXamlAltTabInvokeSwitchItemDecorated[] =
    L"?InvokeSwitchItem@?QIXamlMultitaskingViewController@@XamlAltTabViewController@@UE$AAAXPE$AAUISwitchItem@Multitasking@ComposableShell@Internal@Windows@@@Z";
constexpr wchar_t kTaskGroupHostGetWindowInformationDecorated[] =
    L"?GetWindowInformation@?$produce@UTaskGroupsComponent@implementation@TaskGroups@Shell@Internal@Windows@winrt@@UITaskGroupHost@34567@@impl@winrt@@UEAAHUstruct_Windows_Internal_ApplicationModel_WindowManagement_WindowId@23@PEAPEAX@Z";
constexpr wchar_t kGetSwitchItemForWindowDecorated[] =
    L"?GetSwitchItemForWindow@AppViewDataSourceAdapter@@UEAAJPEAUHWND__@@AEBU_GUID@@PEAPEAX@Z";

const GUID kIID_ISwitchItemDataSource = {
    0x26f57c29,
    0x17a2,
    0x4acc,
    {0xa4, 0x6c, 0x8a, 0xd3, 0x2f, 0xff, 0x70, 0x08},
};
const GUID kIID_ISwitchItem = {
    0x76593595,
    0x88f6,
    0x40c9,
    {0xbd, 0x90, 0x6f, 0x1a, 0x79, 0xae, 0xc5, 0xb8},
};
const GUID kIID_IUnknownLocal = {
    0x00000000,
    0x0000,
    0x0000,
    {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46},
};
const GUID kIID_IInspectableLocal = {
    0xaf86e2e0,
    0xb12d,
    0x4c6a,
    {0x9c, 0x5a, 0xd7, 0xaa, 0x65, 0x10, 0x1e, 0x90},
};
const GUID kIID_IAgileObjectLocal = {
    0x94ea2b94,
    0xe9cc,
    0x49e0,
    {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90},
};

struct WindowIdRaw {
    unsigned long long value = 0;
};

using DisplayAltTab_t = void(__fastcall*)(void* self);
using GetSwitchItemsAbi_t = HRESULT(STDMETHODCALLTYPE*)(void* self,
                                                        IUnknown** vectorView);
using VectorViewGetAtAbi_t = HRESULT(STDMETHODCALLTYPE*)(void* self,
                                                         UINT32 index,
                                                         IUnknown** value);
using VectorViewGetSizeAbi_t = HRESULT(STDMETHODCALLTYPE*)(void* self,
                                                           UINT32* value);
using SwitchItemGetHStringAbi_t = HRESULT(STDMETHODCALLTYPE*)(void* self,
                                                              HSTRING* value);
using NativeInvokeSwitchItem_t = void(__fastcall*)(void* self,
                                                    IUnknown* switchItem);
using TaskGroupHostGetWindowInformation_t = HRESULT(__fastcall*)(
    void* self,
    WindowIdRaw windowId,
    IUnknown** information);
using GetSwitchItemForWindow_t = HRESULT(__fastcall*)(void* self,
                                                       HWND window,
                                                       const GUID& iid,
                                                       void** value);

DisplayAltTab_t g_displayAltTabOriginal = nullptr;
GetSwitchItemsAbi_t g_getSwitchItemsOriginal = nullptr;
NativeInvokeSwitchItem_t g_xamlAltTabInvokeSwitchItemOriginal = nullptr;
TaskGroupHostGetWindowInformation_t g_taskGroupHostGetWindowInformationOriginal = nullptr;
GetSwitchItemForWindow_t g_getSwitchItemForWindowOriginal = nullptr;

std::atomic<bool> g_unloading = false;
std::atomic<bool> g_getterHookInstalled = false;
std::atomic<IUnknown*> g_targetDataSource = nullptr;
std::atomic<unsigned long long> g_displaySequence = 0;
std::atomic<unsigned long long> g_getterSequence = 0;
std::atomic<unsigned long long> g_invokeSequence = 0;
std::atomic<unsigned long long> g_taskGroupSequence = 0;
std::atomic<unsigned long long> g_windowToItemSequence = 0;
std::atomic<unsigned long long> g_exactMappingSequence = 0;
std::atomic<unsigned long long> g_lastVectorLoggedDisplay = ~0ULL;
std::atomic<unsigned long long> g_lastValidationLoggedDisplay = ~0ULL;
thread_local bool g_insideDisplay = false;
thread_local bool g_insideGetter = false;
thread_local bool g_insideExactMapping = false;

bool g_strictCurrentRevision = true;
bool g_diagnosticLogging = true;
bool g_alternateFirstTwoForValidation = true;
UINT32 g_maxLoggedGetterItems = 48;
UINT32 g_maximumMappingAttempts = 3;

std::mutex g_aliasMutex;
std::unordered_map<void*, std::wstring> g_aliasToId;

std::mutex g_mappingMutex;
void* g_lastAdapter = nullptr;
GUID g_lastAdapterIid{};
DWORD g_lastAdapterThread = 0;
ULONGLONG g_lastAdapterTick = 0;
std::unordered_map<HWND, UINT32> g_pendingTaskGroupWindows;
std::unordered_map<HWND, std::wstring> g_resolvedTaskGroupWindows;

struct ScopedFlag {
    bool& flag;
    explicit ScopedFlag(bool& value) : flag(value) { flag = true; }
    ~ScopedFlag() { flag = false; }
    ScopedFlag(const ScopedFlag&) = delete;
    ScopedFlag& operator=(const ScopedFlag&) = delete;
};

template <typename T>
T GetVtableMethod(void* object, size_t byteOffset) {
    if (!object) {
        return nullptr;
    }
    void** vtable = nullptr;
    SIZE_T bytesRead = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), object, &vtable,
                           sizeof(vtable), &bytesRead) ||
        bytesRead != sizeof(vtable) || !vtable) {
        return nullptr;
    }
    void* method = nullptr;
    bytesRead = 0;
    if (!ReadProcessMemory(GetCurrentProcess(),
                           reinterpret_cast<unsigned char*>(vtable) + byteOffset,
                           &method,
                           sizeof(method),
                           &bytesRead) ||
        bytesRead != sizeof(method)) {
        return nullptr;
    }
    return reinterpret_cast<T>(method);
}

bool ReadPointer(const void* address, void** value) {
    if (!address || !value) {
        return false;
    }
    SIZE_T bytesRead = 0;
    return ReadProcessMemory(GetCurrentProcess(), address, value,
                             sizeof(*value), &bytesRead) &&
           bytesRead == sizeof(*value);
}

std::wstring HStringToWStringAndDelete(HSTRING value) {
    if (!value) {
        return {};
    }
    UINT32 length = 0;
    const wchar_t* raw = WindowsGetStringRawBuffer(value, &length);
    std::wstring result = raw ? std::wstring(raw, length) : std::wstring{};
    WindowsDeleteString(value);
    return result;
}

std::wstring ReadSwitchItemId(IUnknown* item) {
    if (!item) {
        return {};
    }
    const auto getter = GetVtableMethod<SwitchItemGetHStringAbi_t>(
        item, kSwitchItemGetIdVtableOffset);
    if (!getter) {
        return {};
    }
    HSTRING value = nullptr;
    const HRESULT hr = getter(item, &value);
    if (FAILED(hr)) {
        if (value) {
            WindowsDeleteString(value);
        }
        return {};
    }
    return HStringToWStringAndDelete(value);
}

IUnknown* GetCanonicalUnknown(IUnknown* object) {
    if (!object) {
        return nullptr;
    }
    IUnknown* identity = nullptr;
    if (FAILED(object->QueryInterface(kIID_IUnknownLocal,
                                      reinterpret_cast<void**>(&identity)))) {
        return nullptr;
    }
    return identity;
}

void RememberAlias(void* object, const std::wstring& id) {
    if (!object || id.empty()) {
        return;
    }
    std::scoped_lock lock(g_aliasMutex);
    g_aliasToId[object] = id;
    IUnknown* identity = GetCanonicalUnknown(reinterpret_cast<IUnknown*>(object));
    if (identity) {
        g_aliasToId[identity] = id;
        identity->Release();
    }
}

std::wstring MatchAlias(void* object) {
    if (!object) {
        return {};
    }
    {
        std::scoped_lock lock(g_aliasMutex);
        const auto direct = g_aliasToId.find(object);
        if (direct != g_aliasToId.end()) {
            return direct->second;
        }
    }
    IUnknown* identity = GetCanonicalUnknown(reinterpret_cast<IUnknown*>(object));
    if (!identity) {
        return {};
    }
    std::wstring result;
    {
        std::scoped_lock lock(g_aliasMutex);
        const auto canonical = g_aliasToId.find(identity);
        if (canonical != g_aliasToId.end()) {
            result = canonical->second;
        }
    }
    identity->Release();
    return result;
}

std::wstring GuidToString(const GUID& guid) {
    wchar_t buffer[64]{};
    swprintf(buffer,
             ARRAYSIZE(buffer),
             L"{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
             guid.Data1,
             guid.Data2,
             guid.Data3,
             guid.Data4[0],
             guid.Data4[1],
             guid.Data4[2],
             guid.Data4[3],
             guid.Data4[4],
             guid.Data4[5],
             guid.Data4[6],
             guid.Data4[7]);
    return buffer;
}

std::wstring GetWindowTitle(HWND window) {
    wchar_t buffer[1024]{};
    const int count = window ? GetWindowTextW(window, buffer, ARRAYSIZE(buffer)) : 0;
    return count > 0 ? std::wstring(buffer, count) : std::wstring{};
}

std::wstring GetWindowClass(HWND window) {
    wchar_t buffer[256]{};
    const int count = window ? GetClassNameW(window, buffer, ARRAYSIZE(buffer)) : 0;
    return count > 0 ? std::wstring(buffer, count) : std::wstring{};
}

DWORD GetWindowPid(HWND window) {
    DWORD pid = 0;
    if (window) {
        GetWindowThreadProcessId(window, &pid);
    }
    return pid;
}

HWND ResolveWindowId(WindowIdRaw id) {
    const HWND candidate = reinterpret_cast<HWND>(
        static_cast<uintptr_t>(id.value));
    return IsWindow(candidate) ? candidate : nullptr;
}

std::wstring FormatWindowId(WindowIdRaw id) {
    wchar_t buffer[32]{};
    swprintf(buffer, ARRAYSIZE(buffer), L"0x%016llX", id.value);
    return buffer;
}

void QueueTaskGroupWindow(HWND window) {
    if (!window) {
        return;
    }
    std::scoped_lock lock(g_mappingMutex);
    if (!g_resolvedTaskGroupWindows.contains(window)) {
        g_pendingTaskGroupWindows.try_emplace(window, 0);
    }
}

void RecordAdapterObservation(void* adapter, const GUID& iid) {
    if (!adapter || !IsEqualGUID(iid, kIID_ISwitchItem)) {
        return;
    }
    std::scoped_lock lock(g_mappingMutex);
    g_lastAdapter = adapter;
    g_lastAdapterIid = iid;
    g_lastAdapterThread = GetCurrentThreadId();
    g_lastAdapterTick = GetTickCount64();
}

void ResolvePendingTaskGroupWindowsOnCurrentThread() {
    if (!g_getSwitchItemForWindowOriginal || g_insideExactMapping) {
        return;
    }

    void* adapter = nullptr;
    GUID iid{};
    DWORD adapterThread = 0;
    ULONGLONG adapterTick = 0;
    std::vector<HWND> pending;
    {
        std::scoped_lock lock(g_mappingMutex);
        adapter = g_lastAdapter;
        iid = g_lastAdapterIid;
        adapterThread = g_lastAdapterThread;
        adapterTick = g_lastAdapterTick;
        for (const auto& [window, attempts] : g_pendingTaskGroupWindows) {
            if (attempts < g_maximumMappingAttempts) {
                pending.push_back(window);
            }
        }
    }

    if (!adapter || !IsEqualGUID(iid, kIID_ISwitchItem) || pending.empty()) {
        return;
    }
    if (adapterThread != GetCurrentThreadId()) {
        Wh_Log(L"[AltTabNativeCal] exactMap deferred reason=adapter-thread-mismatch adapterThread=%lu currentThread=%lu pending=%zu",
               adapterThread, GetCurrentThreadId(), pending.size());
        return;
    }
    const ULONGLONG ageMs = GetTickCount64() - adapterTick;
    if (ageMs > kMaximumAdapterAgeMs) {
        Wh_Log(L"[AltTabNativeCal] exactMap deferred reason=adapter-expired ageMs=%llu pending=%zu",
               ageMs, pending.size());
        return;
    }

    ScopedFlag guard(g_insideExactMapping);
    for (HWND window : pending) {
        void* object = nullptr;
        const HRESULT hr = g_getSwitchItemForWindowOriginal(adapter, window, iid,
                                                             &object);
        std::wstring directId;
        std::wstring matchedId;
        if (SUCCEEDED(hr) && object) {
            directId = ReadSwitchItemId(reinterpret_cast<IUnknown*>(object));
            if (!directId.empty()) {
                RememberAlias(object, directId);
            }
            matchedId = MatchAlias(object);
        }
        const unsigned long long sequence = ++g_exactMappingSequence;
        Wh_Log(L"[AltTabNativeCal] exactMap seq=%llu adapter=%p hwnd=%p pid=%lu class=%s title=%s iid=%s hr=0x%08X object=%p directId=%s matchedId=%s thread=%lu",
               sequence,
               adapter,
               window,
               GetWindowPid(window),
               GetWindowClass(window).c_str(),
               GetWindowTitle(window).c_str(),
               GuidToString(iid).c_str(),
               static_cast<unsigned int>(hr),
               object,
               directId.c_str(),
               matchedId.c_str(),
               GetCurrentThreadId());
        {
            std::scoped_lock lock(g_mappingMutex);
            auto iterator = g_pendingTaskGroupWindows.find(window);
            if (iterator != g_pendingTaskGroupWindows.end()) {
                ++iterator->second;
            }
            if (!directId.empty()) {
                g_resolvedTaskGroupWindows[window] = directId;
                g_pendingTaskGroupWindows.erase(window);
            }
        }
        if (object) {
            reinterpret_cast<IUnknown*>(object)->Release();
        }
    }
}

struct ValidationVectorView final {
    struct Vtable {
        HRESULT(STDMETHODCALLTYPE* QueryInterface)(ValidationVectorView*, REFIID, void**);
        ULONG(STDMETHODCALLTYPE* AddRef)(ValidationVectorView*);
        ULONG(STDMETHODCALLTYPE* Release)(ValidationVectorView*);
        HRESULT(STDMETHODCALLTYPE* GetIids)(ValidationVectorView*, ULONG*, IID**);
        HRESULT(STDMETHODCALLTYPE* GetRuntimeClassName)(ValidationVectorView*, HSTRING*);
        HRESULT(STDMETHODCALLTYPE* GetTrustLevel)(ValidationVectorView*, TrustLevel*);
        HRESULT(STDMETHODCALLTYPE* GetAt)(ValidationVectorView*, UINT32, IUnknown**);
        HRESULT(STDMETHODCALLTYPE* GetSize)(ValidationVectorView*, UINT32*);
        HRESULT(STDMETHODCALLTYPE* IndexOf)(ValidationVectorView*, IUnknown*, UINT32*, boolean*);
        HRESULT(STDMETHODCALLTYPE* GetMany)(ValidationVectorView*, UINT32, UINT32, IUnknown**, UINT32*);
    };

    const Vtable* vtable = &s_vtable;
    std::atomic<ULONG> references{1};
    IUnknown* originalView = nullptr;
    std::vector<IUnknown*> items;
    std::vector<std::wstring> itemIds;
    std::vector<IID> inspectableIids;

    explicit ValidationVectorView(IUnknown* view) : originalView(view) {
        if (!originalView) {
            return;
        }
        IInspectable* inspectable = nullptr;
        if (SUCCEEDED(originalView->QueryInterface(kIID_IInspectableLocal, reinterpret_cast<void**>(&inspectable))) &&
            inspectable) {
            ULONG count = 0;
            IID* iids = nullptr;
            if (SUCCEEDED(inspectable->GetIids(&count, &iids)) && iids) {
                inspectableIids.assign(iids, iids + count);
                CoTaskMemFree(iids);
            }
            inspectable->Release();
        }
    }

    ~ValidationVectorView() {
        for (IUnknown* item : items) {
            if (item) {
                item->Release();
            }
        }
        if (originalView) {
            originalView->Release();
        }
    }

    bool SnapshotAndSwapFirstTwo() {
        if (!originalView) {
            return false;
        }
        const auto getSize = GetVtableMethod<VectorViewGetSizeAbi_t>(
            originalView, kVectorViewGetSizeVtableOffset);
        const auto getAt = GetVtableMethod<VectorViewGetAtAbi_t>(
            originalView, kVectorViewGetAtVtableOffset);
        if (!getSize || !getAt) {
            return false;
        }
        UINT32 size = 0;
        if (FAILED(getSize(originalView, &size))) {
            return false;
        }
        items.reserve(size);
        itemIds.reserve(size);
        for (UINT32 index = 0; index < size; ++index) {
            IUnknown* item = nullptr;
            if (FAILED(getAt(originalView, index, &item)) || !item) {
                if (item) {
                    item->Release();
                }
                return false;
            }
            items.push_back(item);
            itemIds.push_back(ReadSwitchItemId(item));
        }
        if (items.size() >= 2) {
            std::swap(items[0], items[1]);
            std::swap(itemIds[0], itemIds[1]);
        }
        return true;
    }

    static HRESULT STDMETHODCALLTYPE QueryInterfaceImpl(
        ValidationVectorView* self,
        REFIID iid,
        void** result) {
        if (!result) {
            return E_POINTER;
        }
        *result = nullptr;
        if (IsEqualIID(iid, kIID_IUnknownLocal) ||
            IsEqualIID(iid, kIID_IInspectableLocal) ||
            IsEqualIID(iid, kIID_IAgileObjectLocal)) {
            *result = self;
            AddRefImpl(self);
            return S_OK;
        }
        for (const IID& candidate : self->inspectableIids) {
            if (IsEqualIID(iid, candidate)) {
                *result = self;
                AddRefImpl(self);
                return S_OK;
            }
        }
        return E_NOINTERFACE;
    }

    static ULONG STDMETHODCALLTYPE AddRefImpl(ValidationVectorView* self) {
        return ++self->references;
    }

    static ULONG STDMETHODCALLTYPE ReleaseImpl(ValidationVectorView* self) {
        const ULONG references = --self->references;
        if (references == 0) {
            delete self;
        }
        return references;
    }

    static HRESULT STDMETHODCALLTYPE GetIidsImpl(
        ValidationVectorView* self,
        ULONG* count,
        IID** iids) {
        if (!count || !iids) {
            return E_POINTER;
        }
        *count = 0;
        *iids = nullptr;
        if (self->inspectableIids.empty()) {
            return S_OK;
        }
        const size_t bytes = self->inspectableIids.size() * sizeof(IID);
        IID* copy = static_cast<IID*>(CoTaskMemAlloc(bytes));
        if (!copy) {
            return E_OUTOFMEMORY;
        }
        memcpy(copy, self->inspectableIids.data(), bytes);
        *count = static_cast<ULONG>(self->inspectableIids.size());
        *iids = copy;
        return S_OK;
    }

    static HRESULT STDMETHODCALLTYPE GetRuntimeClassNameImpl(
        ValidationVectorView* self,
        HSTRING* value) {
        if (!value) {
            return E_POINTER;
        }
        *value = nullptr;
        if (!self->originalView) {
            return E_NOINTERFACE;
        }
        IInspectable* inspectable = nullptr;
        const HRESULT qi = self->originalView->QueryInterface(
            kIID_IInspectableLocal, reinterpret_cast<void**>(&inspectable));
        if (FAILED(qi) || !inspectable) {
            return FAILED(qi) ? qi : E_NOINTERFACE;
        }
        const HRESULT hr = inspectable->GetRuntimeClassName(value);
        inspectable->Release();
        return hr;
    }

    static HRESULT STDMETHODCALLTYPE GetTrustLevelImpl(
        ValidationVectorView* self,
        TrustLevel* value) {
        if (!value) {
            return E_POINTER;
        }
        if (!self->originalView) {
            return E_NOINTERFACE;
        }
        IInspectable* inspectable = nullptr;
        const HRESULT qi = self->originalView->QueryInterface(
            kIID_IInspectableLocal, reinterpret_cast<void**>(&inspectable));
        if (FAILED(qi) || !inspectable) {
            return FAILED(qi) ? qi : E_NOINTERFACE;
        }
        const HRESULT hr = inspectable->GetTrustLevel(value);
        inspectable->Release();
        return hr;
    }

    static HRESULT STDMETHODCALLTYPE GetAtImpl(
        ValidationVectorView* self,
        UINT32 index,
        IUnknown** value) {
        if (!value) {
            return E_POINTER;
        }
        *value = nullptr;
        if (index >= self->items.size()) {
            return kE_BOUNDS;
        }
        IUnknown* item = self->items[index];
        item->AddRef();
        *value = item;
        return S_OK;
    }

    static HRESULT STDMETHODCALLTYPE GetSizeImpl(
        ValidationVectorView* self,
        UINT32* value) {
        if (!value) {
            return E_POINTER;
        }
        *value = static_cast<UINT32>(self->items.size());
        return S_OK;
    }

    static HRESULT STDMETHODCALLTYPE IndexOfImpl(
        ValidationVectorView* self,
        IUnknown* value,
        UINT32* index,
        boolean* found) {
        if (!index || !found) {
            return E_POINTER;
        }
        *index = 0;
        *found = false;
        IUnknown* requestedIdentity = GetCanonicalUnknown(value);
        if (!requestedIdentity) {
            return S_OK;
        }
        for (UINT32 current = 0; current < self->items.size(); ++current) {
            IUnknown* currentIdentity = GetCanonicalUnknown(self->items[current]);
            const bool equal = currentIdentity == requestedIdentity;
            if (currentIdentity) {
                currentIdentity->Release();
            }
            if (equal) {
                *index = current;
                *found = true;
                break;
            }
        }
        requestedIdentity->Release();
        return S_OK;
    }

    static HRESULT STDMETHODCALLTYPE GetManyImpl(
        ValidationVectorView* self,
        UINT32 startIndex,
        UINT32 capacity,
        IUnknown** value,
        UINT32* actual) {
        if (!actual || (capacity != 0 && !value)) {
            return E_POINTER;
        }
        *actual = 0;
        if (startIndex >= self->items.size()) {
            return S_OK;
        }
        const UINT32 available =
            static_cast<UINT32>(self->items.size() - startIndex);
        const UINT32 count = std::min(capacity, available);
        for (UINT32 offset = 0; offset < count; ++offset) {
            IUnknown* item = self->items[startIndex + offset];
            item->AddRef();
            value[offset] = item;
        }
        *actual = count;
        return S_OK;
    }

    static const Vtable s_vtable;
};

const ValidationVectorView::Vtable ValidationVectorView::s_vtable = {
    &ValidationVectorView::QueryInterfaceImpl,
    &ValidationVectorView::AddRefImpl,
    &ValidationVectorView::ReleaseImpl,
    &ValidationVectorView::GetIidsImpl,
    &ValidationVectorView::GetRuntimeClassNameImpl,
    &ValidationVectorView::GetTrustLevelImpl,
    &ValidationVectorView::GetAtImpl,
    &ValidationVectorView::GetSizeImpl,
    &ValidationVectorView::IndexOfImpl,
    &ValidationVectorView::GetManyImpl,
};

void LogGetterVector(IUnknown* view, unsigned long long sequence) {
    if (!view || !g_diagnosticLogging) {
        return;
    }
    const auto getSize = GetVtableMethod<VectorViewGetSizeAbi_t>(
        view, kVectorViewGetSizeVtableOffset);
    const auto getAt = GetVtableMethod<VectorViewGetAtAbi_t>(
        view, kVectorViewGetAtVtableOffset);
    if (!getSize || !getAt) {
        Wh_Log(L"[AltTabNativeCal] getter vector seq=%llu unavailable view=%p",
               sequence, view);
        return;
    }
    UINT32 size = 0;
    const HRESULT sizeHr = getSize(view, &size);
    Wh_Log(L"[AltTabNativeCal] getter vector seq=%llu view=%p sizeHr=0x%08X size=%u",
           sequence, view, static_cast<unsigned int>(sizeHr), size);
    if (FAILED(sizeHr)) {
        return;
    }
    const UINT32 limit = std::min(size, g_maxLoggedGetterItems);
    for (UINT32 index = 0; index < limit; ++index) {
        IUnknown* item = nullptr;
        const HRESULT hr = getAt(view, index, &item);
        const std::wstring id = SUCCEEDED(hr) ? ReadSwitchItemId(item) : L"";
        if (item && !id.empty()) {
            RememberAlias(item, id);
        }
        Wh_Log(L"[AltTabNativeCal] getter item[%u]=%p hr=0x%08X id=%s",
               index, item, static_cast<unsigned int>(hr), id.c_str());
        if (item) {
            item->Release();
        }
    }
}

void LogValidationVector(const ValidationVectorView* proxy,
                         unsigned long long getterSequence,
                         unsigned long long displaySequence) {
    if (!proxy || !g_diagnosticLogging) {
        return;
    }
    Wh_Log(L"[AltTabNativeCal] validationProxy getterSeq=%llu displaySeq=%llu mode=swap-first-two size=%zu",
           getterSequence, displaySequence, proxy->itemIds.size());
    const UINT32 limit = std::min(
        static_cast<UINT32>(proxy->itemIds.size()), g_maxLoggedGetterItems);
    for (UINT32 index = 0; index < limit; ++index) {
        Wh_Log(L"[AltTabNativeCal] validationProxy item[%u]=%p id=%s",
               index, proxy->items[index], proxy->itemIds[index].c_str());
    }
}

void* FindExactDecoratedSymbol(HMODULE module, const wchar_t* decorated) {
    if (!module || !decorated) {
        return nullptr;
    }
    WH_FIND_SYMBOL symbol{};
    HANDLE find = Wh_FindFirstSymbol(module, nullptr, &symbol);
    if (!find) {
        return nullptr;
    }
    void* result = nullptr;
    do {
        if (symbol.symbolDecorated &&
            wcscmp(symbol.symbolDecorated, decorated) == 0) {
            result = symbol.address;
            break;
        }
    } while (Wh_FindNextSymbol(find, &symbol));
    Wh_FindCloseSymbol(find);
    return result;
}

template <typename T>
bool InstallHook(HMODULE module,
                 const wchar_t* decorated,
                 void* hook,
                 T* original,
                 const wchar_t* label,
                 bool required = false) {
    void* target = FindExactDecoratedSymbol(module, decorated);
    if (!target) {
        Wh_Log(L"[AltTabNativeCal] hook missing label=%s", label);
        return !required;
    }
    if (!Wh_SetFunctionHook(target, hook,
                            reinterpret_cast<void**>(original))) {
        Wh_Log(L"[AltTabNativeCal] hook failed label=%s target=%p", label,
               target);
        return !required;
    }
    Wh_Log(L"[AltTabNativeCal] hook installed label=%s target=%p", label,
           target);
    return true;
}

HRESULT STDMETHODCALLTYPE GetSwitchItemsHook(void* self, IUnknown** view) {
    if (!g_getSwitchItemsOriginal) {
        return E_UNEXPECTED;
    }
    if (g_unloading || g_insideGetter) {
        return g_getSwitchItemsOriginal(self, view);
    }
    ScopedFlag guard(g_insideGetter);

    IUnknown* originalView = nullptr;
    const HRESULT hr = g_getSwitchItemsOriginal(self, &originalView);
    const unsigned long long getterSequence = ++g_getterSequence;
    const unsigned long long displaySequence = g_displaySequence.load();
    Wh_Log(L"[AltTabNativeCal] getter enter getterSeq=%llu displaySeq=%llu self=%p hr=0x%08X view=%p thread=%lu",
           getterSequence,
           displaySequence,
           self,
           static_cast<unsigned int>(hr),
           originalView,
           GetCurrentThreadId());

    if (FAILED(hr) || !originalView) {
        if (view) {
            *view = originalView;
        } else if (originalView) {
            originalView->Release();
        }
        return hr;
    }
    if (!view) {
        originalView->Release();
        return E_POINTER;
    }

    if (g_lastVectorLoggedDisplay.exchange(displaySequence) != displaySequence) {
        LogGetterVector(originalView, getterSequence);
    }
    ResolvePendingTaskGroupWindowsOnCurrentThread();

    const bool shouldSwap = g_alternateFirstTwoForValidation &&
                            (displaySequence % 2ULL == 0ULL);
    if (!shouldSwap) {
        if (g_lastValidationLoggedDisplay.exchange(displaySequence) !=
            displaySequence) {
            Wh_Log(L"[AltTabNativeCal] validationProxy getterSeq=%llu displaySeq=%llu mode=passthrough",
                   getterSequence, displaySequence);
        }
        *view = originalView;
        return S_OK;
    }

    ValidationVectorView* proxy = nullptr;
    try {
        proxy = new (std::nothrow) ValidationVectorView(originalView);
        if (proxy && proxy->SnapshotAndSwapFirstTwo()) {
            if (g_lastValidationLoggedDisplay.exchange(displaySequence) !=
                displaySequence) {
                LogValidationVector(proxy, getterSequence, displaySequence);
            }
            *view = reinterpret_cast<IUnknown*>(proxy);
            return S_OK;
        }
    } catch (...) {
        Wh_Log(L"[AltTabNativeCal] validationProxy getterSeq=%llu creation-exception fallback=passthrough",
               getterSequence);
    }
    if (proxy) {
        delete proxy;
    } else {
        originalView->Release();
    }
    return g_getSwitchItemsOriginal(self, view);
}

bool DiscoverAndHookDataSource(void* host) {
    if (!host) {
        return false;
    }
    void* member = nullptr;
    if (!ReadPointer(reinterpret_cast<unsigned char*>(host) +
                         kHostDataSourceMemberOffset,
                     &member) ||
        !member) {
        return false;
    }
    IUnknown* source = nullptr;
    const HRESULT hr = reinterpret_cast<IUnknown*>(member)->QueryInterface(
        kIID_ISwitchItemDataSource, reinterpret_cast<void**>(&source));
    if (FAILED(hr) || !source) {
        return false;
    }
    IUnknown* previous = g_targetDataSource.exchange(source);
    if (previous) {
        previous->Release();
    }
    if (g_getterHookInstalled) {
        return true;
    }
    const auto getter = GetVtableMethod<GetSwitchItemsAbi_t>(
        source, kDataSourceGetSwitchItemsVtableOffset);
    if (!getter) {
        return false;
    }
    if (!Wh_SetFunctionHook(reinterpret_cast<void*>(getter),
                            reinterpret_cast<void*>(GetSwitchItemsHook),
                            reinterpret_cast<void**>(&g_getSwitchItemsOriginal))) {
        return false;
    }
    if (!Wh_ApplyHookOperations()) {
        return false;
    }
    g_getterHookInstalled = true;
    Wh_Log(L"[AltTabNativeCal] datasource getter hook active source=%p getter=%p",
           source, getter);
    return true;
}

void __fastcall DisplayAltTabHook(void* self) {
    if (!g_displayAltTabOriginal) {
        return;
    }
    if (g_unloading || g_insideDisplay) {
        g_displayAltTabOriginal(self);
        return;
    }
    ScopedFlag guard(g_insideDisplay);
    const unsigned long long sequence = ++g_displaySequence;
    Wh_Log(L"[AltTabNativeCal] display begin seq=%llu self=%p thread=%lu",
           sequence, self, GetCurrentThreadId());
    DiscoverAndHookDataSource(self);
    g_displayAltTabOriginal(self);
    Wh_Log(L"[AltTabNativeCal] display end seq=%llu", sequence);
}

void __fastcall XamlAltTabInvokeSwitchItemHook(void* self,
                                               IUnknown* switchItem) {
    const unsigned long long sequence = ++g_invokeSequence;
    Wh_Log(L"[AltTabNativeCal] nativeInvoke seq=%llu hook=XamlAltTabViewController::InvokeSwitchItem self=%p item=%p id=%s thread=%lu",
           sequence,
           self,
           switchItem,
           ReadSwitchItemId(switchItem).c_str(),
           GetCurrentThreadId());
    if (g_xamlAltTabInvokeSwitchItemOriginal) {
        g_xamlAltTabInvokeSwitchItemOriginal(self, switchItem);
    }
}

HRESULT __fastcall TaskGroupHostGetWindowInformationHook(
    void* self,
    WindowIdRaw windowId,
    IUnknown** information) {
    const HRESULT hr = g_taskGroupHostGetWindowInformationOriginal
                           ? g_taskGroupHostGetWindowInformationOriginal(
                                 self, windowId, information)
                           : E_UNEXPECTED;
    const unsigned long long sequence = ++g_taskGroupSequence;
    const HWND window = ResolveWindowId(windowId);
    QueueTaskGroupWindow(window);
    Wh_Log(L"[AltTabNativeCal] taskGroupWindow seq=%llu hook=GetWindowInformation host=%p raw=%s hwnd=%p pid=%lu class=%s title=%s hr=0x%08X info=%p thread=%lu",
           sequence,
           self,
           FormatWindowId(windowId).c_str(),
           window,
           GetWindowPid(window),
           GetWindowClass(window).c_str(),
           GetWindowTitle(window).c_str(),
           static_cast<unsigned int>(hr),
           information && SUCCEEDED(hr) ? *information : nullptr,
           GetCurrentThreadId());
    return hr;
}

HRESULT __fastcall GetSwitchItemForWindowHook(void* self,
                                               HWND window,
                                               const GUID& iid,
                                               void** value) {
    const HRESULT hr = g_getSwitchItemForWindowOriginal
                           ? g_getSwitchItemForWindowOriginal(self, window, iid,
                                                              value)
                           : E_UNEXPECTED;
    RecordAdapterObservation(self, iid);
    const unsigned long long sequence = ++g_windowToItemSequence;
    void* object = value && SUCCEEDED(hr) ? *value : nullptr;
    std::wstring directId;
    if (object && IsEqualGUID(iid, kIID_ISwitchItem)) {
        directId = ReadSwitchItemId(reinterpret_cast<IUnknown*>(object));
        if (!directId.empty()) {
            RememberAlias(object, directId);
        }
    }
    const std::wstring matchedId = MatchAlias(object);
    Wh_Log(L"[AltTabNativeCal] hwndToItem seq=%llu adapter=%p hwnd=%p pid=%lu class=%s title=%s iid=%s hr=0x%08X object=%p directId=%s matchedId=%s thread=%lu",
           sequence,
           self,
           window,
           GetWindowPid(window),
           GetWindowClass(window).c_str(),
           GetWindowTitle(window).c_str(),
           GuidToString(iid).c_str(),
           static_cast<unsigned int>(hr),
           object,
           directId.c_str(),
           matchedId.c_str(),
           GetCurrentThreadId());
    return hr;
}

bool IsSupportedBuild() {
    using RtlGetVersion_t = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
    const auto rtlGetVersion = reinterpret_cast<RtlGetVersion_t>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
    if (!rtlGetVersion) {
        Wh_Log(L"[AltTabNativeCal] RtlGetVersion unavailable");
        return false;
    }
    RTL_OSVERSIONINFOW version{};
    version.dwOSVersionInfoSize = sizeof(version);
    if (rtlGetVersion(&version) != 0) {
        Wh_Log(L"[AltTabNativeCal] RtlGetVersion failed");
        return false;
    }
    DWORD revision = 0;
    DWORD bytes = sizeof(revision);
    RegGetValueW(HKEY_LOCAL_MACHINE,
                 L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
                 L"UBR",
                 RRF_RT_REG_DWORD,
                 nullptr,
                 &revision,
                 &bytes);
    Wh_Log(L"[AltTabNativeCal] Windows build %lu.%lu",
           version.dwBuildNumber, revision);
    return !g_strictCurrentRevision ||
           (version.dwBuildNumber == kSupportedBuild &&
            revision == kSupportedRevision);
}

void LoadSettings() {
    g_strictCurrentRevision = Wh_GetIntSetting(L"strictCurrentRevision") != 0;
    g_diagnosticLogging = Wh_GetIntSetting(L"diagnosticLogging") != 0;
    g_alternateFirstTwoForValidation =
        Wh_GetIntSetting(L"alternateFirstTwoForValidation") != 0;
    g_maxLoggedGetterItems = static_cast<UINT32>(std::clamp(
        Wh_GetIntSetting(L"maxLoggedGetterItems"), 1, 128));
    g_maximumMappingAttempts = static_cast<UINT32>(std::clamp(
        Wh_GetIntSetting(L"maximumMappingAttempts"), 1, 8));
}

}  // namespace

BOOL Wh_ModInit() {
    LoadSettings();
    if (!IsSupportedBuild()) {
        return FALSE;
    }
    HMODULE module = GetModuleHandleW(L"twinui.pcshell.dll");
    if (!module) {
        Wh_Log(L"[AltTabNativeCal] twinui.pcshell.dll unavailable");
        return FALSE;
    }
    if (!InstallHook(module,
                     kDisplayAltTabDecorated,
                     reinterpret_cast<void*>(DisplayAltTabHook),
                     &g_displayAltTabOriginal,
                     L"XamlAltTabViewHost::DisplayAltTab",
                     true)) {
        return FALSE;
    }
    InstallHook(module,
                kXamlAltTabInvokeSwitchItemDecorated,
                reinterpret_cast<void*>(XamlAltTabInvokeSwitchItemHook),
                &g_xamlAltTabInvokeSwitchItemOriginal,
                L"XamlAltTabViewController::InvokeSwitchItem");
    InstallHook(module,
                kTaskGroupHostGetWindowInformationDecorated,
                reinterpret_cast<void*>(TaskGroupHostGetWindowInformationHook),
                &g_taskGroupHostGetWindowInformationOriginal,
                L"ITaskGroupHost::GetWindowInformation");
    InstallHook(module,
                kGetSwitchItemForWindowDecorated,
                reinterpret_cast<void*>(GetSwitchItemForWindowHook),
                &g_getSwitchItemForWindowOriginal,
                L"AppViewDataSourceAdapter::GetSwitchItemForWindow");
    Wh_Log(L"[AltTabNativeCal] v0.23 active: native-only exact Snap Group mapping and alternating read-only vector-order validation. No XAML bridge, no mouse hook, no accessibility provider, no collection mutation and no pointer traversal.");
    return TRUE;
}

void Wh_ModBeforeUninit() {
    g_unloading = true;
}

void Wh_ModUninit() {
    IUnknown* source = g_targetDataSource.exchange(nullptr);
    if (source) {
        source->Release();
    }
    {
        std::scoped_lock lock(g_aliasMutex);
        g_aliasToId.clear();
    }
    {
        std::scoped_lock lock(g_mappingMutex);
        g_lastAdapter = nullptr;
        g_lastAdapterThread = 0;
        g_lastAdapterTick = 0;
        g_pendingTaskGroupWindows.clear();
        g_resolvedTaskGroupWindows.clear();
    }
}

void Wh_ModSettingsChanged() {
    LoadSettings();
    Wh_Log(L"[AltTabNativeCal] Settings reloaded. Restart Explorer before changing hook behavior.");
}
