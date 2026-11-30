// StrataRegister --register <installdir> | --unregister
//
// Adds or removes the sparse package that gives StrataShell.dll its place in
// the Windows 11 context menu. Exit codes: 0 success, 1 bad arguments,
// 2 registration failed, 3 removal failed.

#include <windows.h>
#include <shlwapi.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Management.Deployment.h>

#include <string>
#include <string_view>

using namespace winrt;
using namespace winrt::Windows::Foundation;
using namespace winrt::Windows::Management::Deployment;

namespace {

constexpr std::wstring_view kPackageName = L"LockeWerks.Strata";
constexpr std::wstring_view kPackageFile = L"Strata.Sparse.msix";

// Uri does not take a bare Windows path reliably, and a path with spaces or
// '#' needs escaping, which UrlCreateFromPath does by the file URI rules.
std::wstring fileUri(const std::wstring& path)
{
    wchar_t buf[4096];
    DWORD len = static_cast<DWORD>(std::size(buf));
    if (FAILED(UrlCreateFromPathW(path.c_str(), buf, &len, 0)))
        return {};
    return std::wstring(buf, len);
}

std::wstring trimSeparators(std::wstring dir)
{
    while (dir.size() > 3 && (dir.back() == L'\\' || dir.back() == L'/'))
        dir.pop_back();
    return dir;
}

void report(const wchar_t* what, const hstring& detail)
{
    std::wstring line = std::wstring(L"StrataRegister: ") + what + L": " + std::wstring(detail) + L"\n";
    OutputDebugStringW(line.c_str());
    // Forge captures the hook's console in silent mode; with no console this
    // write simply fails and the exit code carries the result.
    if (HANDLE err = GetStdHandle(STD_ERROR_HANDLE); err && err != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteConsoleW(err, line.c_str(), static_cast<DWORD>(line.size()), &written, nullptr);
    }
}

int registerPackage(const std::wstring& installDir)
{
    auto dir = trimSeparators(installDir);
    auto packageUri = fileUri(dir + L"\\" + std::wstring(kPackageFile));
    auto externalUri = fileUri(dir);
    if (packageUri.empty() || externalUri.empty())
        return 1;

    PackageManager manager;
    AddPackageOptions options;
    options.ExternalLocationUri(Uri(externalUri));
    // A reinstall of the same or an older build must still replace what is
    // registered, otherwise the menu keeps pointing at the previous layout.
    options.ForceUpdateFromAnyVersion(true);

    auto result = manager.AddPackageByUriAsync(Uri(packageUri), options).get();
    if (FAILED(result.ExtendedErrorCode())) {
        report(L"registration failed", result.ErrorText());
        return 2;
    }
    return 0;
}

int unregisterPackage()
{
    PackageManager manager;
    int rc = 0;
    // Matching by name rather than family name keeps the publisher hash out of
    // this binary; the name is unique to Strata.
    for (auto const& package : manager.FindPackagesForUser(L"")) {
        if (package.Id().Name() != kPackageName)
            continue;
        auto result = manager.RemovePackageAsync(package.Id().FullName()).get();
        if (FAILED(result.ExtendedErrorCode())) {
            report(L"removal failed", result.ErrorText());
            rc = 3;
        }
    }
    return rc;
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    std::wstring_view verb = argc > 1 ? argv[1] : L"";
    try {
        init_apartment(apartment_type::multi_threaded);
        if (verb == L"--register" && argc == 3)
            return registerPackage(argv[2]);
        if (verb == L"--unregister" && argc == 2)
            return unregisterPackage();
    } catch (hresult_error const& e) {
        report(L"error", e.message());
        return verb == L"--unregister" ? 3 : 2;
    }
    report(L"usage", L"StrataRegister --register <installdir> | --unregister");
    return 1;
}
