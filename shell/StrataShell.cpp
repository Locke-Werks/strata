// "Inspect with Strata" for the Windows 11 Explorer context menu.
//
// Explorer only puts an IExplorerCommand in the top-level menu when the verb
// comes from a packaged app, so this DLL is declared as a COM server inside the
// sparse package in shell/package and is never registered through HKCR.

#include <windows.h>
#include <shobjidl_core.h>
#include <shlwapi.h>
#include <wrl/module.h>
#include <wrl/implements.h>

#include <string>

using Microsoft::WRL::ClassicCom;
using Microsoft::WRL::InhibitRoOriginateError;
using Microsoft::WRL::Module;
using Microsoft::WRL::InProc;
using Microsoft::WRL::RuntimeClass;
using Microsoft::WRL::RuntimeClassFlags;

namespace {

// Opening a whole folder's worth of files at once would bury the desktop in
// windows; past this the rest of the selection is ignored.
constexpr DWORD kMaxInstances = 16;

std::wstring moduleDirectory()
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&moduleDirectory), &self);
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        DWORD n = GetModuleFileNameW(self, path.data(), static_cast<DWORD>(path.size()));
        if (n == 0)
            return {};
        if (n < path.size()) {
            path.resize(n);
            break;
        }
        if (path.size() >= 32768)
            return {};
        path.resize(path.size() * 2);
    }
    auto slash = path.find_last_of(L'\\');
    return slash == std::wstring::npos ? std::wstring{} : path.substr(0, slash);
}

std::wstring guiPath()
{
    auto dir = moduleDirectory();
    return dir.empty() ? std::wstring{} : dir + L"\\StrataGui.exe";
}

// Quoting per the CommandLineToArgvW rules, so a path ending in a backslash or
// holding a quote reaches StrataGui intact.
void appendQuoted(std::wstring& out, const std::wstring& arg)
{
    out.push_back(L'"');
    size_t backslashes = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
            continue;
        }
        if (c == L'"')
            out.append(backslashes * 2 + 1, L'\\');
        else
            out.append(backslashes, L'\\');
        backslashes = 0;
        out.push_back(c);
    }
    out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
}

bool launch(const std::wstring& exe, const std::wstring& file)
{
    std::wstring cmd;
    appendQuoted(cmd, exe);
    cmd.push_back(L' ');
    appendQuoted(cmd, file);

    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_DEFAULT_ERROR_MODE, nullptr,
                        nullptr, &si, &pi))
        return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

} // namespace

class __declspec(uuid("1689715D-8299-48FA-932A-6A4AABFAE71C")) InspectCommand final
    : public RuntimeClass<RuntimeClassFlags<ClassicCom | InhibitRoOriginateError>, IExplorerCommand>
{
public:
    IFACEMETHODIMP GetTitle(IShellItemArray*, LPWSTR* name) override
    {
        return SHStrDupW(L"Inspect with Strata", name);
    }

    IFACEMETHODIMP GetIcon(IShellItemArray*, LPWSTR* icon) override
    {
        auto exe = guiPath();
        if (exe.empty()) {
            *icon = nullptr;
            return E_FAIL;
        }
        return SHStrDupW((exe + L",0").c_str(), icon);
    }

    IFACEMETHODIMP GetToolTip(IShellItemArray*, LPWSTR* tip) override
    {
        *tip = nullptr;
        return E_NOTIMPL;
    }

    IFACEMETHODIMP GetCanonicalName(GUID* guid) override
    {
        *guid = __uuidof(InspectCommand);
        return S_OK;
    }

    IFACEMETHODIMP GetState(IShellItemArray*, BOOL, EXPCMDSTATE* state) override
    {
        // The manifest already limits the verb to media extensions, so there is
        // nothing to inspect here and doing no I/O keeps the menu fast.
        *state = ECS_ENABLED;
        return S_OK;
    }

    IFACEMETHODIMP Invoke(IShellItemArray* items, IBindCtx*) override
    {
        if (!items)
            return S_OK;
        auto exe = guiPath();
        if (exe.empty())
            return E_FAIL;

        DWORD count = 0;
        if (FAILED(items->GetCount(&count)))
            return E_FAIL;
        if (count > kMaxInstances)
            count = kMaxInstances;

        for (DWORD i = 0; i < count; ++i) {
            IShellItem* item = nullptr;
            if (FAILED(items->GetItemAt(i, &item)))
                continue;
            PWSTR path = nullptr;
            // Items without a filesystem path (inside a zip, on a phone) have
            // nothing StrataGui could map, so they are skipped.
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                launch(exe, path);
                CoTaskMemFree(path);
            }
            item->Release();
        }
        return S_OK;
    }

    IFACEMETHODIMP GetFlags(EXPCMDFLAGS* flags) override
    {
        *flags = ECF_DEFAULT;
        return S_OK;
    }

    IFACEMETHODIMP EnumSubCommands(IEnumExplorerCommand** commands) override
    {
        *commands = nullptr;
        return E_NOTIMPL;
    }
};

CoCreatableClass(InspectCommand)

STDAPI DllGetClassObject(REFCLSID clsid, REFIID iid, void** out)
{
    return Module<InProc>::GetModule().GetClassObject(clsid, iid, out);
}

STDAPI DllCanUnloadNow()
{
    return Module<InProc>::GetModule().GetObjectCount() == 0 ? S_OK : S_FALSE;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
        DisableThreadLibraryCalls(module);
    return TRUE;
}
