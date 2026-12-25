#include "naim/core/windows_private_directory.h"

#if defined(_WIN32)
#include <string>
#include <system_error>
#include <vector>

#include "windows_private_path_security.h"

#include <aclapi.h>
#include <sddl.h>

namespace naim {
namespace {

[[noreturn]] void ThrowSecurityError(const char* operation, DWORD status = GetLastError()) {
  throw std::system_error(static_cast<int>(status), std::system_category(), operation);
}

}  // namespace

detail::WindowsPrivatePathSecurity::WindowsPrivatePathSecurity(bool directory) {
  HANDLE raw = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)) {
    ThrowSecurityError("cannot read Windows user token");
  }
  const std::unique_ptr<void, decltype(&CloseHandle)> token(raw, CloseHandle);
  DWORD size = 0;
  if (GetTokenInformation(token.get(), TokenUser, nullptr, 0, &size) ||
      GetLastError() != ERROR_INSUFFICIENT_BUFFER || size == 0) {
    ThrowSecurityError("cannot size Windows user token");
  }
  std::vector<unsigned char> data(size);
  if (!GetTokenInformation(token.get(), TokenUser, data.data(), size, &size)) {
    ThrowSecurityError("cannot read Windows user SID");
  }
  const auto* user = reinterpret_cast<const TOKEN_USER*>(data.data());
  LPWSTR sid_text = nullptr;
  if (!ConvertSidToStringSidW(user->User.Sid, &sid_text)) {
    ThrowSecurityError("cannot encode Windows user SID");
  }
  const std::unique_ptr<wchar_t, decltype(&LocalFree)> sid(sid_text, LocalFree);
  const std::wstring acl_text = directory
      ? std::wstring(L"D:P(A;OICI;FA;;;") + sid.get() + L")(A;OICI;FA;;;SY)"
      : std::wstring(L"D:P(A;;FA;;;") + sid.get() + L")(A;;FA;;;SY)";
  PSECURITY_DESCRIPTOR descriptor_raw = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          acl_text.c_str(), SDDL_REVISION_1, &descriptor_raw, nullptr)) {
    ThrowSecurityError("cannot make Windows private path ACL");
  }
  descriptor_.reset(descriptor_raw);
  attributes_ = {sizeof(SECURITY_ATTRIBUTES), descriptor_.get(), FALSE};
}

void detail::WindowsPrivatePathSecurity::Apply(HANDLE path) const {
  BOOL present = FALSE;
  BOOL defaulted = FALSE;
  PACL acl = nullptr;
  if (!GetSecurityDescriptorDacl(descriptor_.get(), &present, &acl, &defaulted)) {
    ThrowSecurityError("cannot read Windows private path ACL");
  }
  if (!present || acl == nullptr) {
    ThrowSecurityError("missing Windows private path ACL", ERROR_INVALID_ACL);
  }
  const DWORD status = SetSecurityInfo(path, SE_FILE_OBJECT,
                                       DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                       nullptr, nullptr, acl, nullptr);
  if (status != ERROR_SUCCESS) {
    ThrowSecurityError("cannot set Windows private path ACL", status);
  }
}

void CreateWindowsPrivateDirectory(const std::filesystem::path& path) {
  detail::WindowsPrivatePathSecurity security(true);
  if (!CreateDirectoryW(path.c_str(), security.attributes())) {
    ThrowSecurityError("cannot create Windows private directory");
  }
}

}  // namespace naim
#endif
