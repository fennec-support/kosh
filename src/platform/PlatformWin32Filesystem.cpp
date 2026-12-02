/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This routed Win32 source fragment implements path roots, canonicalization,
 * globbing, trust checks, metadata, current-directory references, descriptor
 * opening, temporary files, locks, directories, links, permissions,
 * mounted-filesystem queries, executable lookup, and file operations. The
 * split confines Windows pathname rules and filesystem interfaces to the
 * filesystem backend.
 */

#include "../CLI.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../base/Common.hpp"
#include "../base/Debug.hpp"
#include "../base/Trace.hpp"
#include "../util/Utils.hpp"
#include "Platform.hpp"

namespace koshka {

namespace os {

enum class unc_trailing_separator_mode : u8
{
  Exclude,
  Include,
};

static pure fn
unc_share_end(StringView                  path,
              usize                       position,
              unc_trailing_separator_mode separator_mode) wontthrow -> usize
{
  unused(Path::next_component(path, position));
  unused(Path::next_component(path, position));
  if (separator_mode == unc_trailing_separator_mode::Include &&
      position < path.length && is_directory_separator(path[position]))
  {
    position++;
  }

  return position;
}

static fn
filetime_ticks(FILETIME time) wontthrow -> u64
{
  ULARGE_INTEGER ticks{};
  ticks.LowPart  = time.dwLowDateTime;
  ticks.HighPart = time.dwHighDateTime;

  return ticks.QuadPart;
}

static fn
filetime_unix_seconds(FILETIME time) wontthrow -> i64
{
  return static_cast<i64>(filetime_ticks(time) / 10000000ULL - 11644473600ULL);
}

static fn
filetime_nanoseconds(FILETIME time) wontthrow -> u32
{
  return static_cast<u32>(filetime_ticks(time) % 10000000ULL * 100ULL);
}

static fn
fill_file_identity(const BY_HANDLE_FILE_INFORMATION &identity,
                   file_status                      &status) wontthrow -> void
{
  status.device_id = identity.dwVolumeSerialNumber;
  status.file_id   = (static_cast<u64>(identity.nFileIndexHigh) << 32) |
                   identity.nFileIndexLow;
  status.has_file_identity = true;
}

static fn
open_path_for_query(const wchar_t *wide_path, DWORD access, DWORD flags)
    wontthrow
    -> HANDLE
{
  return CreateFileW(wide_path, access,
                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                     nullptr, OPEN_EXISTING, flags, nullptr);
}

static fn
path_attributes(StringView path) wontthrow -> DWORD
{
  let const wide_path = path_to_wide(path, heap_allocator());

  if (!wide_path.has_value()) return INVALID_FILE_ATTRIBUTES;

  return GetFileAttributesW(wide_path->begin());
}

/* Windows reports ERROR_PATH_NOT_FOUND for a path below a regular file. the
   nearest existing ancestor decides, and a regular file there sets
   ERROR_DIRECTORY, as ENOTDIR does on POSIX. */
static fn
mark_path_below_file(StringView path) wontthrow -> void
{
  let const original_error = GetLastError();
  let const root_length    = path_root_length(path);
  usize     end            = path.length;

  loop {
    while (end > root_length && !is_directory_separator(path[end - 1])) {
      end--;
    }

    while (end > root_length && is_directory_separator(path[end - 1])) {
      end--;
    }

    if (end <= root_length) break;

    let const attributes = path_attributes(path.substring_of_length(0, end));

    if (attributes == INVALID_FILE_ATTRIBUTES) continue;

    if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
      SetLastError(ERROR_DIRECTORY);

      return;
    }

    break;
  }

  SetLastError(original_error);
}

static fn
is_trusted_owner_sid(PSID sid) wontthrow -> bool
{
  if (sid == nullptr || IsValidSid(sid) == FALSE) {
    return false;
  }

  if (IsWellKnownSid(sid, WinLocalSystemSid) != FALSE) return true;
  if (IsWellKnownSid(sid, WinBuiltinAdministratorsSid) != FALSE) return true;

  PSID trusted_installer = nullptr;

  if (ConvertStringSidToSidW(L"S-1-5-80-956008885-3418522649-1831038044-"
                             L"1853292631-2271478464",
                             &trusted_installer) == FALSE)
  {
    return false;
  }

  defer { LocalFree(trusted_installer); };

  return EqualSid(sid, trusted_installer) != FALSE;
}

static constexpr DWORD FILE_CHANGE_ACCESS_MASK =
    FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES |
    FILE_DELETE_CHILD | DELETE | WRITE_DAC | WRITE_OWNER | GENERIC_WRITE |
    GENERIC_ALL;
static constexpr DWORD DIRECTORY_REPLACE_ACCESS_MASK =
    FILE_DELETE_CHILD | DELETE | WRITE_DAC | WRITE_OWNER | GENERIC_ALL;

static fn
find_security_problem(PSID owner, PACL dacl, DWORD change_access_mask) wontthrow
    -> Maybe<StringView>
{
  if (!is_trusted_owner_sid(owner)) {
    return StringView{
        "is not owned by SYSTEM, Administrators, or TrustedInstaller"};
  }

  if (dacl == nullptr) {
    return StringView{"has no access control list, so anyone may write it"};
  }

  for (DWORD index = 0; index < dacl->AceCount; index++) {
    void *entry = nullptr;
    if (GetAce(dacl, index, &entry) == FALSE) {
      return StringView{"has an access control entry that cannot be read"};
    }

    let const *header = static_cast<const ACE_HEADER *>(entry);

    if ((header->AceFlags & INHERIT_ONLY_ACE) != 0) continue;

    switch (header->AceType) {
    case ACCESS_DENIED_ACE_TYPE:
    case ACCESS_DENIED_OBJECT_ACE_TYPE:
    case ACCESS_DENIED_CALLBACK_ACE_TYPE:
    case ACCESS_DENIED_CALLBACK_OBJECT_ACE_TYPE: continue;
    case ACCESS_ALLOWED_ACE_TYPE:                break;

    default:
      return StringView{"has an access control entry kosh cannot interpret"};
    }

    let const *allowed = static_cast<const ACCESS_ALLOWED_ACE *>(entry);

    if ((allowed->Mask & change_access_mask) == 0) continue;

    let const sid = const_cast<DWORD *>(&allowed->SidStart);

    if (!is_trusted_owner_sid(sid)) {
      return StringView{"lets an account other than SYSTEM, Administrators, "
                        "or TrustedInstaller change it"};
    }
  }

  return None;
}

static fn
check_template_security(HANDLE handle, bool directory) throws -> void
{
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(handle, &info))
    throw Error{last_system_error_message()};
  if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
    throw Error{"refusing to use a reparse point"};
  if (((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) != directory)
    throw Error{"unexpected file type in the template path"};

  PSID                 owner      = nullptr;
  PACL                 dacl       = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  let const            result =
      GetSecurityInfo(handle, SE_FILE_OBJECT,
                      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                      &owner, nullptr, &dacl, nullptr, &descriptor);
  if (result != ERROR_SUCCESS) {
    SetLastError(result);
    throw Error{last_system_error_message()};
  }
  defer { LocalFree(descriptor); };

  let const mask =
      directory ? DIRECTORY_REPLACE_ACCESS_MASK : FILE_CHANGE_ACCESS_MASK;
  if (let const problem = find_security_problem(owner, dacl, mask);
      problem.has_value())
  {
    let const subject =
        directory ? StringView{"parent directory "} : StringView{"file "};
    throw Error{subject + *problem};
  }
}

/* Win32's path-based creates can follow a replaced ancestor. NtCreateFile
   accepts one component relative to an already checked directory handle. The
   LSA string/object attributes have the native ABI; using them avoids mixing
   the conflicting ntsecapi.h and winternl.h types in this translation unit. */
static fn
open_template_component(HANDLE               parent,
                        LSA_UNICODE_STRING  &name,
                        PSECURITY_DESCRIPTOR security,
                        bool                 directory,
                        HANDLE              &handle) wontthrow -> DWORD
{
  struct io_status_block
  {
    union
    {
      NTSTATUS status;
      void    *pointer;
    } result;
    ULONG_PTR information;
  };
  using nt_create_file_fn = NTSTATUS(NTAPI *)(
      HANDLE *, ACCESS_MASK, LSA_OBJECT_ATTRIBUTES *, io_status_block *,
      LARGE_INTEGER *, ULONG, ULONG, ULONG, ULONG, void *, ULONG);
  static let const nt_create_file = [] {
    let const address =
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreateFile");
    nt_create_file_fn function = nullptr;
    static_assert(sizeof(function) == sizeof(address));
    __builtin_memcpy(&function, &address, sizeof(function));
    return function;
  }();
  if (!nt_create_file) return ERROR_PROC_NOT_FOUND;

  constexpr ULONG       CASE_INSENSITIVE = 0x40, DONT_REPARSE = 0x1000;
  constexpr ULONG       OPEN_EXISTING_ONLY = 1, CREATE_NEW_ONLY = 2;
  constexpr ULONG       DIRECTORY_ONLY = 1, SYNCHRONOUS_IO = 0x20,
                        OPEN_REPARSE_POINT = 0x00200000;
  LSA_OBJECT_ATTRIBUTES attributes{};
  attributes.Length             = sizeof(attributes);
  attributes.RootDirectory      = parent;
  attributes.ObjectName         = &name;
  attributes.Attributes         = CASE_INSENSITIVE | DONT_REPARSE;
  attributes.SecurityDescriptor = security;

  let const creating = security != nullptr;
  let       access   = SYNCHRONIZE | FILE_READ_ATTRIBUTES;
  if (directory) access |= READ_CONTROL | FILE_TRAVERSE;
  if (creating) access |= DELETE | (directory ? 0 : FILE_GENERIC_WRITE);
  let const share =
      directory  ? FILE_SHARE_READ | FILE_SHARE_WRITE
      : creating ? 0
                 : FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
  io_status_block io{};
  let const       status = nt_create_file(
      &handle, access, &attributes, &io, nullptr, FILE_ATTRIBUTE_NORMAL, share,
      creating ? CREATE_NEW_ONLY : OPEN_EXISTING_ONLY,
      SYNCHRONOUS_IO | OPEN_REPARSE_POINT | (directory ? DIRECTORY_ONLY : 0),
      nullptr, 0);
  return status < 0 ? LsaNtStatusToWinError(status) : ERROR_SUCCESS;
}

static fn
discard_template_entry(HANDLE handle) wontthrow -> void
{
  FILE_DISPOSITION_INFO disposition{TRUE};
  unused(SetFileInformationByHandle(handle, FileDispositionInfo, &disposition,
                                    sizeof(disposition)));
}

fn
create_system_template(const Path &path, StringView contents) throws
    -> bool
{
  let text = path.view();
  if (text.starts_with(StringView{"\\\\?\\"})) text = text.substring(4);
  if (text.length < 4 || utils::ascii_to_lower(text[0]) < 'a' ||
      utils::ascii_to_lower(text[0]) > 'z' || text[1] != ':' ||
      !is_directory_separator(text[2]) ||
      is_directory_separator(text[text.length - 1]) ||
      text.find_character('\0').has_value())
    throw Error{"expected an absolute local template path"};

  let wide = utf8_to_wide(text.substring(3), heap_allocator());
  if (!wide.has_value()) throw Error{last_system_error_message()};
  wchar_t drive[]{static_cast<wchar_t>(text[0]), L':', L'\\', L'\0'};
  let     root = DirectoryReference{CreateFileW(
      drive, FILE_TRAVERSE | FILE_READ_ATTRIBUTES | READ_CONTROL,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
  if (!root.is_valid()) throw Error{last_system_error_message()};
  /* A drive letter can denote a network share or a substituted directory.
     Require the held object itself to be a local volume GUID root. */
  constexpr wchar_t VOLUME_ROOT[] =
      L"\\\\?\\Volume{00000000-0000-0000-0000-000000000000}\\";
  wchar_t   resolved[countof(VOLUME_ROOT)];
  let const length = GetFinalPathNameByHandleW(
      root.get(), resolved, countof(resolved), VOLUME_NAME_GUID);
  if (!length) throw Error{last_system_error_message()};
  if (length != countof(resolved) - 1 || resolved[length - 1] != L'\\')
    throw Error{"the template drive is not a local volume root"};
  DWORD flags = 0;
  if (!GetVolumeInformationByHandleW(root.get(), nullptr, 0, nullptr, nullptr,
                                     &flags, nullptr, 0))
    throw Error{last_system_error_message()};
  if (!(flags & FILE_PERSISTENT_ACLS))
    throw Error{"volume does not enforce file permissions"};
  check_template_security(root.get(), true);

  /* ProgramData can grant users the right to add children. Assign the owner
     and a protected DACL at creation, never by fixing up an existing entry.
     Windows refuses an owner SID the caller is not entitled to assign. */
  PSECURITY_DESCRIPTOR security = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FRFX;;;WD)",
          SDDL_REVISION_1, &security, nullptr))
    throw Error{last_system_error_message()};
  defer { LocalFree(security); };

  struct directory_entry_handle
  {
    HANDLE handle;
    bool   created;
  };
  ArrayList<directory_entry_handle> directories{heap_allocator()};
  bool                              installed = false;
  defer {
    while (!directories.is_empty()) {
      let const entry = directories.back();
      if (!installed && entry.created) discard_template_entry(entry.handle);
      CloseHandle(entry.handle);
      directories.pop_back();
    }
  };

  HANDLE parent = root.get();
  let   *part   = wide->begin();
  loop {
    while (*part == L'\\' || *part == L'/')
      ++part;
    let *end = part;
    while (*end && *end != L'\\' && *end != L'/') {
      if (*end == L':') throw Error{"refusing an alternate data stream"};
      ++end;
    }
    let const length = static_cast<usize>(end - part);
    if (length == 0 || end[-1] == L'.' || end[-1] == L' ' ||
        length > USHRT_MAX / sizeof(wchar_t))
      throw Error{"invalid component in the template path"};
    let const          bytes = static_cast<USHORT>(length * sizeof(wchar_t));
    LSA_UNICODE_STRING name{bytes, bytes, part};
    HANDLE             handle    = INVALID_HANDLE_VALUE;
    let const          directory = *end != L'\0';
    if (directory) directories.reserve(directories.count() + 1);

    DWORD error =
        open_template_component(parent, name, nullptr, directory, handle);
    if (!directory && error == ERROR_SUCCESS) {
      CloseHandle(handle);
      return false;
    }
    bool created = false;
    if (error == ERROR_FILE_NOT_FOUND && directory) {
      error   = open_template_component(parent, name, security, true, handle);
      created = error == ERROR_SUCCESS;
      if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS) {
        error = open_template_component(parent, name, nullptr, true, handle);
      }
    } else if (error == ERROR_FILE_NOT_FOUND) {
      wchar_t temporary[48];
      for (u64 nonce = get_startup_random();; ++nonce) {
        let const count =
            swprintf(temporary, countof(temporary), L"%lckosh-template-%llx",
                     part[0] == L'.' ? L'_' : L'.',
                     static_cast<unsigned long long>(nonce));
        GUARANTEE(count > 0 && static_cast<usize>(count) < countof(temporary));
        let const          size = static_cast<USHORT>(count * sizeof(wchar_t));
        LSA_UNICODE_STRING staging_name{size, size, temporary};
        error = open_template_component(parent, staging_name, security, false,
                                        handle);
        if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS) break;
      }
    }
    if (error != ERROR_SUCCESS) {
      SetLastError(error);
      throw Error{last_system_error_message()};
    }
    if (directory) {
      directories.push({handle, created});
      check_template_security(handle, true);
      parent = handle;
      part   = end + 1;
      continue;
    }

    defer {
      if (!installed) discard_template_entry(handle);
      CloseHandle(handle);
    };
    check_template_security(handle, false);
    if (!write_all(handle, contents.data, contents.length) ||
        !FlushFileBuffers(handle))
      throw Error{last_system_error_message()};
    /* Publish relative to the pinned directory, without replacing a winner. */
    let const info_size = sizeof(FILE_RENAME_INFO) + bytes;
    let       storage   = ArrayList<u8>{heap_allocator()};
    storage.reserve(info_size);
    let *rename_info = reinterpret_cast<FILE_RENAME_INFO *>(storage.begin());
    rename_info->ReplaceIfExists = FALSE;
    rename_info->RootDirectory   = parent;
    rename_info->FileNameLength  = bytes;
    memcpy(rename_info->FileName, part, bytes);
    if (!SetFileInformationByHandle(handle, FileRenameInfo, rename_info,
                                    static_cast<DWORD>(info_size)))
    {
      let const reason = GetLastError();
      if (reason == ERROR_FILE_EXISTS || reason == ERROR_ALREADY_EXISTS)
        return false;
      throw Error{last_system_error_message()};
    }
    installed = true;
    return true;
  }
}

fn
read_system_owned_file(const Path &path) throws -> system_file_reading
{
  let       reading   = system_file_reading{};
  let const wide_path = path_to_wide(path.view(), heap_allocator());

  if (!wide_path.has_value()) return reading;

  let const handle = CreateFileW(
      wide_path->begin(), GENERIC_READ | READ_CONTROL, FILE_SHARE_READ, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

  if (handle == INVALID_HANDLE_VALUE) {
    if (last_system_error_is_missing_file()) return reading;

    reading.rejection =
        "Unable to read '" + path.text() + "': " + last_system_error_message();

    return reading;
  }

  defer { unused(close_fd(handle)); };

  PSID                 owner      = nullptr;
  PACL                 dacl       = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  let const            file_result =
      GetSecurityInfo(handle, SE_FILE_OBJECT,
                      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                      &owner, nullptr, &dacl, nullptr, &descriptor);
  if (file_result != ERROR_SUCCESS) {
    SetLastError(file_result);
    reading.rejection = "Unable to inspect '" + path.text() +
                        "': " + last_system_error_message();

    return reading;
  }

  defer { LocalFree(descriptor); };

  if (let const problem =
          find_security_problem(owner, dacl, FILE_CHANGE_ACCESS_MASK);
      problem.has_value())
  {
    reading.rejection = "Ignoring '" + path.text() + "', which " + *problem;

    return reading;
  }

  let const directory      = path.parent_or_current();
  let const wide_directory = path_to_wide(directory.view(), heap_allocator());

  if (!wide_directory.has_value()) return reading;

  PSID                 directory_owner      = nullptr;
  PACL                 directory_dacl       = nullptr;
  PSECURITY_DESCRIPTOR directory_descriptor = nullptr;
  let const            directory_result     = GetNamedSecurityInfoW(
      wide_directory->begin(), SE_FILE_OBJECT,
      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &directory_owner,
      nullptr, &directory_dacl, nullptr, &directory_descriptor);

  if (directory_result != ERROR_SUCCESS) {
    SetLastError(directory_result);
    reading.rejection = "Unable to inspect '" + directory.text() +
                        "': " + last_system_error_message();

    return reading;
  }

  defer { LocalFree(directory_descriptor); };

  if (let const problem = find_security_problem(directory_owner, directory_dacl,
                                                DIRECTORY_REPLACE_ACCESS_MASK);
      problem.has_value())
  {
    reading.rejection = "Ignoring '" + path.text() + "', whose directory '" +
                        directory.text() + "' " + *problem;

    return reading;
  }

  /* at this point: handle is open for reading, and find_security_problem()
     accepted both the file and its directory. */
  reading.contents = read_fd_to_string(handle, heap_allocator());
  if (!reading.contents.has_value()) {
    reading.rejection =
        "Unable to read '" + path.text() + "': " + last_system_error_message();
  }

  return reading;
}

fn
canonical_path(const Path &path) wontthrow -> Maybe<Path>
{
  let const text = path.view();

  if (text.is_empty()) return koshka::None;
  let const has_extended_prefix =
      text.length >= 4 && is_directory_separator(text[0]) &&
      is_directory_separator(text[1]) && text[2] == '?' &&
      is_directory_separator(text[3]);

  let const do_resolve_direct =
      [has_extended_prefix](const Path &candidate) wontthrow -> Maybe<Path> {
    let const wide_candidate = path_to_wide(candidate.view(), heap_allocator());

    if (!wide_candidate.has_value()) return koshka::None;
    let const handle = open_path_for_query(wide_candidate->begin(), 0,
                                           FILE_FLAG_BACKUP_SEMANTICS);

    if (handle == INVALID_HANDLE_VALUE) {
      let const open_error = GetLastError();
      let const attributes = GetFileAttributesW(wide_candidate->begin());

      if (attributes == INVALID_FILE_ATTRIBUTES ||
          (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
      {
        SetLastError(open_error);
        if (open_error == ERROR_PATH_NOT_FOUND) {
          mark_path_below_file(candidate.view());
        }

        return koshka::None;
      }

      let const full_length =
          GetFullPathNameW(wide_candidate->begin(), 0, nullptr, nullptr);

      if (full_length == 0) return koshka::None;

      let full = ArrayList<wchar_t>{heap_allocator()};

      full.reserve(full_length);

      let const written = GetFullPathNameW(wide_candidate->begin(), full_length,
                                           full.begin(), nullptr);

      if (written == 0 || written >= full_length) {
        return koshka::None;
      }

      let const full_text = wide_to_utf8(
          full.begin(), static_cast<usize>(written), heap_allocator());

      if (!full_text.has_value()) return koshka::None;

      return Path{full_text->view()};
    }
    defer {
      let const error = GetLastError();

      CloseHandle(handle);
      SetLastError(error);
    };

    constexpr DWORD path_format = FILE_NAME_NORMALIZED | VOLUME_NAME_DOS;
    let const       required =
        GetFinalPathNameByHandleW(handle, nullptr, 0, path_format);

    if (required == 0) return koshka::None;

    let buffer = ArrayList<wchar_t>{heap_allocator()};

    buffer.reserve(required);

    let const length = GetFinalPathNameByHandleW(handle, buffer.begin(),
                                                 required, path_format);
    if (length == 0 || length >= required) {
      return koshka::None;
    }

    let const resolved_text = wide_to_utf8(
        buffer.begin(), static_cast<usize>(length), heap_allocator());

    if (!resolved_text.has_value()) return koshka::None;

    let const resolved = resolved_text->view();

    if (has_extended_prefix) return Path{resolved};
    if (resolved.starts_with(StringView{"\\\\?\\UNC\\"})) {
      let unc_path = String{heap_allocator(), "\\\\"};

      unc_path += resolved.substring(8);

      return Path{unc_path.view()};
    }

    if (resolved.starts_with(StringView{"\\\\?\\"}))
      return Path{resolved.substring(4)};

    return Path{resolved};
  };

  let   has_dot_component = false;
  usize scan_position     = 0;

  while (scan_position < text.length) {
    while (scan_position < text.length &&
           is_directory_separator(text[scan_position]))
    {
      scan_position++;
    }

    let const component_start = scan_position;

    while (scan_position < text.length &&
           !is_directory_separator(text[scan_position]))
    {
      scan_position++;
    }

    let const component_length = scan_position - component_start;

    if ((component_length == 1 && text[component_start] == '.') ||
        (component_length == 2 && text[component_start] == '.' &&
         text[component_start + 1] == '.'))
    {
      has_dot_component = true;
      break;
    }
  }

  if (!has_dot_component) return do_resolve_direct(path);

  usize position = 0;
  let   resolved = Path{};

  if (text.length >= 7 && is_directory_separator(text[0]) &&
      is_directory_separator(text[1]) && text[2] == '?' &&
      is_directory_separator(text[3]) && text[5] == ':' &&
      is_directory_separator(text[6]))
  {
    resolved = Path{text.substring_of_length(0, 7)};
    position = 7;
  } else if (text.length >= 8 && is_directory_separator(text[0]) &&
             is_directory_separator(text[1]) && text[2] == '?' &&
             is_directory_separator(text[3]) &&
             utils::ascii_to_lower(text[4]) == 'u' &&
             utils::ascii_to_lower(text[5]) == 'n' &&
             utils::ascii_to_lower(text[6]) == 'c' &&
             is_directory_separator(text[7]))
  {
    position = unc_share_end(text, 8, unc_trailing_separator_mode::Exclude);
    resolved = Path{text.substring_of_length(0, position)};
  } else if (text.length >= 2 && is_directory_separator(text[0]) &&
             is_directory_separator(text[1]))
  {
    position = unc_share_end(text, 2, unc_trailing_separator_mode::Exclude);
    resolved = Path{text.substring_of_length(0, position)};
  } else if (text.length >= 3 && text[1] == ':' &&
             is_directory_separator(text[2]))
  {
    resolved = Path{text.substring_of_length(0, 3)};
    position = 3;
  } else {
    wchar_t initial_input[4]{};
    bool    should_read_current_directory = false;

    if (text.length >= 2 && text[1] == ':') {
      initial_input[0] = static_cast<wchar_t>(text[0]);
      initial_input[1] = L':';
      initial_input[2] = L'.';
      position         = 2;
    } else if (is_directory_separator(text[0])) {
      initial_input[0] = static_cast<wchar_t>(text[0]);
      position         = 1;
    } else {
      should_read_current_directory = true;
    }

    let const required =
        should_read_current_directory
            ? GetCurrentDirectoryW(0, nullptr)
            : GetFullPathNameW(initial_input, 0, nullptr, nullptr);

    if (required == 0) {
      return koshka::None;
    }

    let initial_path = ArrayList<wchar_t>{heap_allocator()};

    initial_path.reserve(required);
    let const initial_length =
        should_read_current_directory
            ? GetCurrentDirectoryW(required, initial_path.begin())
            : GetFullPathNameW(initial_input, required, initial_path.begin(),
                               nullptr);

    if (initial_length == 0 || initial_length >= required) {
      return koshka::None;
    }

    let const initial_text =
        wide_to_utf8(initial_path.begin(), static_cast<usize>(initial_length),
                     heap_allocator());

    if (!initial_text.has_value()) {
      return koshka::None;
    }

    resolved = Path{initial_text->view()};
  }

  let initial_resolved = do_resolve_direct(resolved);

  if (!initial_resolved.has_value()) return koshka::None;
  resolved = initial_resolved.take();

  while (position < text.length) {
    while (position < text.length && is_directory_separator(text[position])) {
      position++;
    }

    if (position >= text.length) break;

    let const component_start = position;

    while (position < text.length && !is_directory_separator(text[position])) {
      position++;
    }

    let candidate = resolved.clone();

    candidate.append(
        text.substring_of_length(component_start, position - component_start));

    let component_resolved = do_resolve_direct(candidate);

    if (!component_resolved.has_value()) return koshka::None;
    resolved = component_resolved.take();
  }

  return resolved;
}

fn
path_from_file_id(StringView, u64) wontthrow -> Maybe<Path>
{
  return None;
}

fn
directory_is_trusted_for_exec(const Path &directory) wontthrow -> bool
{
  /* PATH already grants programs in this directory execution authority.
     Windows has no POSIX writable-mode rejection. A relative directory
     resolves against the current directory, which a cloned repository can
     control. */

  return directory.is_absolute() && directory.is_directory();
}

pure fn
path_is_absolute(StringView path) wontthrow -> bool
{
  if (path.length == 0) return false;
  if (is_directory_separator(path.data[0])) return true;

  return path.length >= 3 && path.data[1] == ':' &&
         is_directory_separator(path.data[2]);
}

pure fn
path_is_drive_relative(StringView path) wontthrow -> bool
{
  return path.length >= 2 && path[1] == ':' &&
         (path.length == 2 || !is_directory_separator(path[2]));
}

fn
resolve_drive_relative_path(StringView path) throws -> Maybe<Path>
{
  if (!path_is_drive_relative(path)) return None;

  wchar_t drive_current_directory[4]{static_cast<wchar_t>(path[0]), L':', L'.',
                                     L'\0'};
  let const required =
      GetFullPathNameW(drive_current_directory, 0, nullptr, nullptr);

  if (required == 0) return None;

  let buffer = ArrayList<wchar_t>{heap_allocator()};

  buffer.reserve(static_cast<usize>(required));

  let const length = GetFullPathNameW(drive_current_directory, required,
                                      buffer.begin(), nullptr);

  if (length == 0 || length >= required) {
    return None;
  }

  let const text = wide_to_utf8(buffer.begin(), static_cast<usize>(length),
                                heap_allocator());
  if (!text.has_value()) return None;

  let result = Path{text->view()};

  if (path.length > 2) result.append(path.substring(2));

  return result;
}

pure fn
path_root_length(StringView path) wontthrow -> usize
{
  if (path.length >= 7 && is_directory_separator(path[0]) &&
      is_directory_separator(path[1]) && path[2] == '?' &&
      is_directory_separator(path[3]) && path[5] == ':' &&
      is_directory_separator(path[6]))
  {
    return 7;
  }

  if (path.length >= 8 && is_directory_separator(path[0]) &&
      is_directory_separator(path[1]) && path[2] == '?' &&
      is_directory_separator(path[3]) &&
      utils::ascii_to_lower(path[4]) == 'u' &&
      utils::ascii_to_lower(path[5]) == 'n' &&
      utils::ascii_to_lower(path[6]) == 'c' && is_directory_separator(path[7]))
  {
    return unc_share_end(path, 8, unc_trailing_separator_mode::Include);
  }

  if (path.length >= 2 && is_directory_separator(path[0]) &&
      is_directory_separator(path[1]))
  {
    return unc_share_end(path, 2, unc_trailing_separator_mode::Include);
  }

  if (path.length >= 3 && path[1] == ':' && is_directory_separator(path[2])) {
    return 3;
  }

  if (path.length >= 1 && is_directory_separator(path[0])) {
    return 1;
  }

  return 0;
}

fn
temp_directory_path() throws -> String
{
  if (let from_environment = get_environment_variable("TEMP");
      from_environment.has_value() && !from_environment->is_empty() &&
      path_is_directory(from_environment->view()))
  {
    return from_environment.take();
  }

  return String{heap_allocator(), "C:\\Windows\\Temp"};
}

static fn
is_named_pipe_path(StringView path) wontthrow -> bool
{
  return path.starts_with(StringView{"\\\\.\\pipe\\"});
}

static fn
named_pipe_exists(StringView path) wontthrow -> bool
{
  let const wide_path = path_to_wide(path, heap_allocator());

  if (!wide_path.has_value()) return false;

  if (WaitNamedPipeW(wide_path->begin(), NMPWAIT_NOWAIT) != FALSE) return true;

  return GetLastError() == ERROR_SEM_TIMEOUT;
}

cold fn
path_exists(StringView path) wontthrow -> bool
{
  if (is_mapped_dev_null(path)) return true;
  if (is_named_pipe_path(path)) return named_pipe_exists(path);

  return path_attributes(path) != INVALID_FILE_ATTRIBUTES;
}

cold fn
path_is_directory(StringView path) wontthrow -> bool
{
  let const attributes = path_attributes(path);

  return attributes != INVALID_FILE_ATTRIBUTES &&
         (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

fn
path_is_regular_file(StringView path) wontthrow -> bool
{
  if (is_named_pipe_path(path)) return false;

  let const attributes = path_attributes(path);

  return attributes != INVALID_FILE_ATTRIBUTES &&
         (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

fn
path_is_symbolic_link(StringView path) wontthrow -> bool
{
  let const attributes = path_attributes(path);

  return attributes != INVALID_FILE_ATTRIBUTES &&
         (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

fn
path_is_block_device(StringView) wontthrow -> bool
{
  return false;
}
fn
path_is_character_device(StringView path) wontthrow -> bool
{
  return is_mapped_dev_null(path);
}
fn
path_is_fifo(StringView path) wontthrow -> bool
{
  return is_named_pipe_path(path) && named_pipe_exists(path);
}
fn
path_is_socket(StringView) wontthrow -> bool
{
  return false;
}

fn
path_has_setuid_bit(StringView) wontthrow -> bool
{
  return false;
}
fn
path_has_setgid_bit(StringView) wontthrow -> bool
{
  return false;
}
fn
path_has_sticky_bit(StringView) wontthrow -> bool
{
  return false;
}
fn
path_is_owned_by_effective_user(StringView) wontthrow -> bool
{
  return false;
}
fn
path_is_owned_by_effective_group(StringView) wontthrow -> bool
{
  return false;
}

static fn
read_standard_attributes(StringView                 path,
                         WIN32_FILE_ATTRIBUTE_DATA &data) wontthrow -> bool
{
  let const wide_path = path_to_wide(path, heap_allocator());

  if (!wide_path.has_value()) return false;

  return GetFileAttributesExW(wide_path->begin(), GetFileExInfoStandard,
                              &data) != 0;
}

fn
path_file_size(StringView path) wontthrow -> Maybe<u64>
{
  WIN32_FILE_ATTRIBUTE_DATA data{};

  if (!read_standard_attributes(path, data)) return None;
  if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) return None;

  return (static_cast<u64>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
}

fn
path_modification_time(StringView path) wontthrow -> Maybe<i64>
{
  WIN32_FILE_ATTRIBUTE_DATA data{};

  if (!read_standard_attributes(path, data)) return None;

  let const     windows_ticks = filetime_ticks(data.ftLastWriteTime);
  constexpr u64 WINDOWS_TO_UNIX_EPOCH_TICKS = 116444736000000000ULL;

  if (windows_ticks < WINDOWS_TO_UNIX_EPOCH_TICKS) return i64{0};

  return static_cast<i64>((windows_ticks - WINDOWS_TO_UNIX_EPOCH_TICKS) /
                          10000000ULL);
}

fn
paths_are_same_file(StringView first, StringView second) wontthrow -> bool
{
  let const wide_first = path_to_wide(first, heap_allocator());

  if (!wide_first.has_value()) return false;

  let const wide_second = path_to_wide(second, heap_allocator());

  if (!wide_second.has_value()) return false;

  let const first_handle =
      open_path_for_query(wide_first->begin(), 0, FILE_FLAG_BACKUP_SEMANTICS);

  if (first_handle == INVALID_HANDLE_VALUE) return false;

  let const second_handle =
      open_path_for_query(wide_second->begin(), 0, FILE_FLAG_BACKUP_SEMANTICS);

  if (second_handle == INVALID_HANDLE_VALUE) {
    let const error = GetLastError();

    CloseHandle(first_handle);
    SetLastError(error);

    return false;
  }

  BY_HANDLE_FILE_INFORMATION first_info{}, second_info{};
  let const                  did_read_both =
      GetFileInformationByHandle(first_handle, &first_info) != 0 &&
      GetFileInformationByHandle(second_handle, &second_info) != 0;
  let const error = did_read_both ? ERROR_SUCCESS : GetLastError();

  CloseHandle(first_handle);
  CloseHandle(second_handle);
  if (!did_read_both) {
    SetLastError(error);

    return false;
  }

  /* at this point: first_info and second_info hold the identity of both
     files, and both handles are closed. */
  return first_info.dwVolumeSerialNumber == second_info.dwVolumeSerialNumber &&
         first_info.nFileIndexHigh == second_info.nFileIndexHigh &&
         first_info.nFileIndexLow == second_info.nFileIndexLow;
}

fn
paths_match_for_history(StringView first, StringView second) wontthrow -> bool
{
  return first == second || paths_are_same_file(first, second);
}

fn
path_is_newer_than(StringView first, StringView second) wontthrow -> bool
{
  WIN32_FILE_ATTRIBUTE_DATA first_data{}, second_data{};

  if (!read_standard_attributes(first, first_data)) return false;
  if (!read_standard_attributes(second, second_data)) return false;

  /* at this point: first_data and second_data hold the last write times of
     first and second. */
  return CompareFileTime(&first_data.ftLastWriteTime,
                         &second_data.ftLastWriteTime) > 0;
}

fn
path_is_readable(StringView path) wontthrow -> bool
{
  if (is_named_pipe_path(path)) return named_pipe_exists(path);

  let const wide_path = path_to_wide(path, heap_allocator());

  return wide_path.has_value() && _waccess(wide_path->begin(), 4) == 0;
}

fn
path_is_writable(StringView path) wontthrow -> bool
{
  if (is_named_pipe_path(path)) return named_pipe_exists(path);

  let const wide_path = path_to_wide(path, heap_allocator());

  return wide_path.has_value() && _waccess(wide_path->begin(), 2) == 0;
}

fn
path_is_executable(const Path &path) wontthrow -> bool
{
  return path_is_regular_file(path.view());
}

cold fn
read_current_directory() throws -> Path
{
  let const required = GetCurrentDirectoryW(0, nullptr);

  if (required == 0) return Path{};

  let buffer = ArrayList<wchar_t>{heap_allocator()};

  buffer.reserve(required);

  let const length = GetCurrentDirectoryW(required, buffer.begin());

  if (length == 0 || length >= required) {
    return Path{};
  }

  let const path = wide_to_utf8(buffer.begin(), static_cast<usize>(length),
                                heap_allocator());

  if (!path.has_value()) return Path{};

  return Path{path->view()};
}

fn
change_current_directory(StringView path) throws -> ErrorOr<ok>
{
  const String path_string{heap_allocator(), path};
  let const    wide_path = path_to_wide(path, heap_allocator());

  if (!wide_path.has_value() || SetCurrentDirectoryW(wide_path->begin()) == 0) {
    return Error{"Could not change directory to '" + path_string +
                 "': " + os::last_system_error_message()};
  }

  return Success;
}

fn
reference_current_directory() wontthrow -> DirectoryReference
{
  return DirectoryReference{
      open_path_for_query(L".", 0, FILE_FLAG_BACKUP_SEMANTICS)};
}

fn
restore_current_directory(const DirectoryReference &reference) wontthrow -> bool
{
  if (!reference.is_valid()) return false;

  constexpr DWORD path_format = FILE_NAME_NORMALIZED | VOLUME_NAME_DOS;
  let const       required =
      GetFinalPathNameByHandleW(reference.get(), nullptr, 0, path_format);

  if (required == 0) return false;

  let path = ArrayList<wchar_t>{heap_allocator()};

  path.reserve(required);

  let const length = GetFinalPathNameByHandleW(reference.get(), path.begin(),
                                               required, path_format);

  if (length == 0 || length >= required) {
    return false;
  }

  /* at this point: path holds the final path of the directory behind
     reference, and the buffer has room for a terminating nul after length. */
  if (length >= 8 &&
      memcmp(path.begin(), L"\\\\?\\UNC\\", 8 * sizeof(wchar_t)) == 0)
  {
    memmove(path.begin() + 2, path.begin() + 8, (length - 7) * sizeof(wchar_t));
    path.begin()[0] = L'\\';
    path.begin()[1] = L'\\';

    return SetCurrentDirectoryW(path.begin()) != 0;
  }

  let const *restored_path =
      length >= 4 && memcmp(path.begin(), L"\\\\?\\", 4 * sizeof(wchar_t)) == 0
          ? path.begin() + 4
          : path.begin();

  return SetCurrentDirectoryW(restored_path) != 0;
}

static pure fn
directory_entry_kind(DWORD attributes) wontthrow -> Path::EntryKind
{
  if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
    return Path::EntryKind::Symlink;
  if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
    return Path::EntryKind::Directory;

  return Path::EntryKind::Regular;
}

DirectoryCursor::DirectoryCursor(DirectoryCursor &&other) wontthrow
    : m_handle(other.m_handle), m_entry(other.m_entry),
      m_has_first_entry(other.m_has_first_entry)
{
  other.m_handle = INVALID_HANDLE_VALUE;
}

fn
DirectoryCursor::operator=(DirectoryCursor &&other)
    wontthrow -> DirectoryCursor &
{
  if (this != &other) {
    close();
    m_handle          = other.m_handle;
    m_entry           = other.m_entry;
    m_has_first_entry = other.m_has_first_entry;
    other.m_handle    = INVALID_HANDLE_VALUE;
  }

  return *this;
}

fn
DirectoryCursor::open(const Path &directory,
                      bool        should_follow_symlink) throws -> void
{
  close();
  if (!should_follow_symlink && directory.is_symbolic_link()) return;

  let pattern = String{heap_allocator(), directory.view()};
  if (!directory.has_trailing_separator()) pattern.push(DIRECTORY_SEPARATOR);
  pattern.push('*');
  open_search_pattern(pattern.view(), heap_allocator());
}

fn
DirectoryCursor::open_search_pattern(StringView pattern,
                                     Allocator  allocator) throws -> void
{
  let const wide_pattern = path_to_wide(pattern, allocator);
  if (!wide_pattern.has_value()) return;

  m_handle          = FindFirstFileW(wide_pattern->begin(), &m_entry);
  m_has_first_entry = is_open();
}

fn
DirectoryCursor::next(Allocator allocator) throws
    -> Maybe<Path::DirectoryChild>
{
  return next(allocator, nullptr);
}

fn
DirectoryCursor::next(Allocator allocator, bool *did_fail_read) throws
    -> Maybe<Path::DirectoryChild>
{
  while (is_open()) {
    if (!m_has_first_entry && FindNextFileW(m_handle, &m_entry) == 0) {
      let const error = GetLastError();

      close();
      if (did_fail_read != nullptr) {
        *did_fail_read = error != ERROR_NO_MORE_FILES;
        SetLastError(error);
      }
      break;
    }
    m_has_first_entry = false;
    let const *name   = m_entry.cFileName;
    if (name[0] == L'.' &&
        (name[1] == L'\0' || (name[1] == L'.' && name[2] == L'\0')))
    {
      continue;
    }
    let text =
        wide_to_utf8(name, static_cast<usize>(lstrlenW(name)), allocator);
    if (!text.has_value()) {
      if (did_fail_read == nullptr) continue;

      let const error = GetLastError();

      *did_fail_read = true;
      close();
      SetLastError(error);
      return None;
    }

    return Path::DirectoryChild{text.take(),
                                directory_entry_kind(m_entry.dwFileAttributes)};
  }

  return None;
}

fn
DirectoryCursor::close() wontthrow -> void
{
  if (is_open()) {
    FindClose(m_handle);
    m_handle = INVALID_HANDLE_VALUE;
  }
  m_has_first_entry = false;
}

pure fn
DirectoryCursor::is_open() const wontthrow -> bool
{
  return m_handle != INVALID_HANDLE_VALUE;
}

/* memory: one String per entry and the entries list, both from allocator.
           the caller owns them.
   time:   one FindFirstFileW() call, then one FindNextFileW() call per entry.
           O(entries), with no sorting. */
cold fn
list_directory_typed(StringView dir, Allocator allocator) throws
    -> Maybe<ArrayList<Path::DirectoryChild>>
{
  let pattern = String{allocator, dir};

  pattern.push(DIRECTORY_SEPARATOR);
  pattern.push('*');

  let cursor = DirectoryCursor{};

  cursor.open_search_pattern(pattern.view(), allocator);

  return cursor.collect(allocator);
}

cold fn
list_directory_for_batch(StringView dir, Allocator allocator) throws
    -> directory_batch_listing
{
  return {list_directory_typed(dir, allocator), None};
}

cold fn
list_directory_status(StringView dir, Allocator allocator) throws
    -> Maybe<ArrayList<directory_status_entry>>
{
  let children = list_directory_typed(dir, allocator);

  if (!children.has_value()) return None;

  let entries = ArrayList<directory_status_entry>{allocator};

  entries.reserve(children->count());

  for (let &child : *children)
    entries.push(directory_status_entry{steal(child)});

  let paths = ArrayList<Path>{allocator};
  let batch = Batch{allocator};

  paths.reserve(entries.count());
  batch.reserve(entries.count());

  for (let const &entry : entries) {
    let path = Path{dir, allocator};

    path.append(entry.child.name.view());
    paths.push(steal(path));
  }

  for (usize index = 0; index < entries.count(); index++)
    batch.add(BatchOperation::lstat(paths[index], entries[index].status));

  let const results = batch.execute();

  for (usize index = 0; index < entries.count(); index++)
    entries[index].has_status = results[index].error_number == 0;

  return entries;
}

fn
open_file_descriptor(StringView path, file_open_mode mode) -> Maybe<descriptor>
{
  DWORD access      = GENERIC_WRITE;
  DWORD disposition = OPEN_EXISTING;

  switch (mode) {
  case file_open_mode::Truncate: disposition = CREATE_ALWAYS; break;

  case file_open_mode::TruncateNoClobber: disposition = CREATE_NEW; break;

  case file_open_mode::Append:
  case file_open_mode::AppendPrivate:
    access      = FILE_APPEND_DATA;
    disposition = OPEN_ALWAYS;
    break;

  case file_open_mode::Read:
  case file_open_mode::ReadNonblocking: access = GENERIC_READ; break;

  case file_open_mode::Write: disposition = OPEN_ALWAYS; break;

  case file_open_mode::ReadWrite:
    access      = GENERIC_READ | GENERIC_WRITE;
    disposition = OPEN_ALWAYS;
    break;
  }

  let const is_named_pipe = is_named_pipe_path(path);

  /* CREATE_NEW fails on the NUL device, so the device opens as existing. */
  if (is_named_pipe || is_mapped_dev_null(path)) {
    disposition = OPEN_EXISTING;
  }

  /* Non-inheritable, execute_program() flips it only while spawning the
     child. */
  SECURITY_ATTRIBUTES att{};

  att.nLength              = sizeof(SECURITY_ATTRIBUTES);
  att.bInheritHandle       = FALSE;
  att.lpSecurityDescriptor = nullptr; /* NOLINT */

  let const path_text = is_mapped_dev_null(path) ? StringView{"NUL"} : path;
  let const wide_path = path_to_wide(path_text, heap_allocator());

  if (!wide_path.has_value()) return koshka::None;

  let const deadline_milliseconds = GetTickCount64() + 2000;

  loop {
    HANDLE handle = CreateFileW(wide_path->begin(), access,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, &att,
                                disposition, FILE_ATTRIBUTE_NORMAL, nullptr);

    if (handle != INVALID_HANDLE_VALUE) return handle;

    if (!is_named_pipe || GetLastError() != ERROR_PIPE_BUSY) {
      return koshka::None;
    }

    let const now_milliseconds = GetTickCount64();

    if (now_milliseconds >= deadline_milliseconds) return koshka::None;

    WaitNamedPipeW(
        wide_path->begin(),
        static_cast<DWORD>(deadline_milliseconds - now_milliseconds));
  }
}

fn
open_file_descriptor_until_signal(StringView     path,
                                  file_open_mode mode,
                                  bool          &did_signal_arrive) throws
    -> Maybe<descriptor>
{
  did_signal_arrive = false;

  return open_file_descriptor(path, mode);
}

/* memory: wide_path and absolute_path use heap_allocator() and are freed on
           return. the caller releases the descriptor with
   release_process_lock(). time:   regular files retry LockFileEx(). directories
   retry an exclusive CreateFileW(). blocking retries sleep 10 ms without a
   deadline. immediate waits return on the first lock conflict. other errors and
           pending interrupts also end a failed attempt. */
fn
acquire_process_lock(StringView       path,
                     lock_inheritance inheritance,
                     lock_wait        wait) throws -> Maybe<descriptor>
{
  let const wide_path = path_to_wide(path, heap_allocator());

  if (!wide_path.has_value()) return None;

  let const path_attributes = GetFileAttributesW(wide_path->begin());
  let const is_directory    = path_attributes != INVALID_FILE_ATTRIBUTES &&
                           (path_attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;

  constexpr wchar_t LOCK_NAME[]      = L".kosh-flock.lock";
  constexpr usize   LOCK_NAME_LENGTH = countof(LOCK_NAME) - 1;
  let const         required =
      GetFullPathNameW(wide_path->begin(), 0, nullptr, nullptr);

  if (required == 0) return None;

  let absolute_path = ArrayList<wchar_t>{heap_allocator()};

  absolute_path.reserve(static_cast<usize>(required) + LOCK_NAME_LENGTH + 1);

  let length = GetFullPathNameW(wide_path->begin(), required,
                                absolute_path.begin(), nullptr);

  if (length == 0 || length >= required) {
    return None;
  }

  if (is_directory) {
    if (absolute_path.begin()[length - 1] != L'\\' &&
        absolute_path.begin()[length - 1] != L'/')
    {
      absolute_path.begin()[length++] = L'\\';
    }

    memcpy(absolute_path.begin() + length, LOCK_NAME, sizeof(LOCK_NAME));
  }

  SECURITY_ATTRIBUTES attributes{
      sizeof(SECURITY_ATTRIBUTES), nullptr,
      inheritance == lock_inheritance::Inherited ? TRUE : FALSE};

  if (!is_directory) {
    let const file =
        CreateFileW(absolute_path.begin(), GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    &attributes, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

    if (file == INVALID_HANDLE_VALUE) return None;

    loop {
      OVERLAPPED lock_range{};

      lock_range.Offset     = MAXDWORD - 1;
      lock_range.OffsetHigh = MAXDWORD;

      if (LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                     0, 1, 0, &lock_range) != 0)
      {
        return file;
      }

      let const error = GetLastError();

      if (error != ERROR_LOCK_VIOLATION || wait == lock_wait::Immediate ||
          INTERRUPT_REQUESTED)
      {
        CloseHandle(file);
        SetLastError(error);

        return None;
      }

      Sleep(10);
    }
  }

  loop {
    let const lock = CreateFileW(
        absolute_path.begin(), GENERIC_READ | GENERIC_WRITE, 0, &attributes,
        OPEN_ALWAYS, FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_NORMAL, nullptr);

    if (lock != INVALID_HANDLE_VALUE) return lock;

    let const error = GetLastError();

    if (error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION) {
      return None;
    }

    if (wait == lock_wait::Immediate || INTERRUPT_REQUESTED) {
      return None;
    }

    Sleep(10);
  }
}

fn
release_process_lock(descriptor lock) wontthrow -> void
{
  unused(close_fd(lock));
}

fn
write_to_temp_file(StringView content) -> Maybe<descriptor>
{
  wchar_t   temp_dir[MAX_PATH];
  let const temp_directory_length = GetTempPathW(MAX_PATH, temp_dir);

  if (temp_directory_length == 0 || temp_directory_length >= MAX_PATH) {
    return koshka::None;
  }

  wchar_t temp_path[MAX_PATH];

  if (GetTempFileNameW(temp_dir, L"kos", 0, temp_path) == 0)
    return koshka::None;

  HANDLE handle = CreateFileW(
      temp_path, GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
      FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);

  if (handle == INVALID_HANDLE_VALUE) {
    let const error = GetLastError();

    DeleteFileW(temp_path);
    SetLastError(error);

    return koshka::None;
  }

  if (!write_all(handle, content.data, content.count())) {
    close_fd(handle);

    return koshka::None;
  }

  LARGE_INTEGER beginning{};

  if (SetFilePointerEx(handle, beginning, nullptr, FILE_BEGIN) == FALSE) {
    close_fd(handle);

    return koshka::None;
  }

  /* at this point: handle is open for reading and writing at offset 0, and
     FILE_FLAG_DELETE_ON_CLOSE removes the file when the handle closes. */
  return handle;
}

/* memory: the returned Path is a String from heap_allocator(), owned by the
           caller. the temporary file stays on disk until the caller removes it.
   time:   at most 256 GetTempFileNameW() and CreateFileW() attempts, then one
           write_all() and one close. */
fn
write_to_named_temp_file(const Path &directory,
                         StringView  prefix,
                         StringView  content) -> Maybe<Path>
{
  if (prefix.find_character('\\').has_value() ||
      prefix.find_character('/').has_value())
  {
    return None;
  }

  let const wide_directory = path_to_wide(directory.view(), heap_allocator());

  if (!wide_directory.has_value()) return None;
  let const wide_prefix = utf8_to_wide(prefix, heap_allocator());

  if (!wide_prefix.has_value()) return None;

  wchar_t   prefix_text[4]{L'x', L'x', L'x', L'\0'};
  let const prefix_length = static_cast<usize>(lstrlenW(wide_prefix->begin()));

  memcpy(prefix_text, wide_prefix->begin(),
         (prefix_length < 3 ? prefix_length : 3) * sizeof(wchar_t));

  wchar_t temp_path[MAX_PATH];
  HANDLE  handle = INVALID_HANDLE_VALUE;

  for (u32 attempt = 1; attempt <= 256; attempt++) {
    let unique = static_cast<UINT>(
        (GetCurrentProcessId() ^ GetTickCount() ^ attempt) & 0xffffU);

    /* a zero uUnique makes GetTempFileNameW() create the file, so the
       CREATE_NEW open below fails on that attempt. */
    if (unique == 0) unique = 1;
    if (GetTempFileNameW(wide_directory->begin(), prefix_text, unique,
                         temp_path) == 0)
    {
      continue;
    }

    handle = CreateFileW(temp_path, GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                         FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (handle != INVALID_HANDLE_VALUE) break;
  }

  if (handle == INVALID_HANDLE_VALUE) return None;

  /* at this point: handle is open for writing, and CREATE_NEW created the
     file at temp_path in this call. */

  if (!write_all(handle, content.data, content.count())) {
    let const error = GetLastError();

    unused(close_fd(handle));
    unused(DeleteFileW(temp_path));
    SetLastError(error);

    return None;
  }

  if (!close_fd(handle)) {
    let const error = GetLastError();

    unused(DeleteFileW(temp_path));
    SetLastError(error);

    return None;
  }

  let const path = wide_to_utf8(
      temp_path, static_cast<usize>(lstrlenW(temp_path)), heap_allocator());

  if (!path.has_value()) {
    let const error = GetLastError();

    unused(DeleteFileW(temp_path));
    SetLastError(error);

    return None;
  }

  return Path{path->view()};
}

fn
replace_file_beside(const Path &target,
                    StringView  name_prefix,
                    StringView  contents,
                    u32         mode,
                    Maybe<u32>  group_id) throws -> void
{
  unused(group_id);

  let const directory = target.parent_or_current();
  let const temporary =
      write_to_named_temp_file(directory, name_prefix, contents);

  if (!temporary.has_value()) {
    throw Error{"Unable to write a file in '" + directory.text() +
                "': " + last_system_error_message()};
  }

  let const do_discard = [&](StringView action)
                             throws {
    let const message = last_system_error_message();

    unused(remove_file(temporary->view()));
    throw Error{StringView{"Unable to "} + action + " '" + target.text() +
                "': " + message};
  };

  if (!set_file_mode(temporary->view(), mode)) do_discard("set the mode of");
  if (!sync_path(temporary->view(), sync_mode::All)) {
    do_discard("flush the replacement of");
  }

  if (!rename_path(temporary->view(), target.view())) do_discard("replace");
  if (!sync_path(directory.view(), sync_mode::All)) {
    LOG(Info, "flushing the directory '%s' after replacing '%s' failed: %s",
        directory.text().c_str(), target.text().c_str(),
        last_system_error_message().c_str());
  }
}

fn
make_temp_directory(const Path &directory, StringView prefix) throws
    -> Maybe<Path>
{
  if (prefix.find_character('\\').has_value() ||
      prefix.find_character('/').has_value())
  {
    return None;
  }

  for (u32 attempt = 1; attempt <= 256; attempt++) {
    let directory_name = String{heap_allocator(), prefix};

    directory_name += "_";
    directory_name +=
        String::from(GetCurrentProcessId(), heap_allocator()).view();
    directory_name += "_";
    directory_name += String::from(GetTickCount64(), heap_allocator()).view();
    directory_name += "_";
    directory_name += String::from(attempt, heap_allocator()).view();

    let candidate = Path{directory.text()};

    candidate.append(directory_name.view());

    let const wide_candidate = path_to_wide(candidate.view(), heap_allocator());

    if (wide_candidate.has_value() &&
        CreateDirectoryW(wide_candidate->begin(), nullptr) != 0)
    {
      return candidate;
    }

    if (GetLastError() != ERROR_ALREADY_EXISTS) return None;
  }

  SetLastError(ERROR_FILE_EXISTS);

  return None;
}

fn
make_directory(StringView path, u32 mode) wontthrow -> bool
{
  unused(mode);

  let const wide_path = path_to_wide(path, heap_allocator());

  return wide_path.has_value() &&
         CreateDirectoryW(wide_path->begin(), nullptr) != 0;
}

fn
set_file_mode(StringView path, u32 mode) wontthrow -> bool
{
  let const is_owner_writable = (mode & 0200u) != 0;
  let const wide_path         = path_to_wide(path, heap_allocator());

  if (!wide_path.has_value()) return false;

  let attributes = GetFileAttributesW(wide_path->begin());

  if (attributes == INVALID_FILE_ATTRIBUTES) return false;
  if (is_owner_writable)
    attributes &= ~FILE_ATTRIBUTE_READONLY;
  else
    attributes |= FILE_ATTRIBUTE_READONLY;

  return SetFileAttributesW(wide_path->begin(), attributes) != FALSE;
}

fn
create_hard_link(StringView target, StringView link_path) wontthrow -> bool
{
  let const wide_target = path_to_wide(target, heap_allocator());

  if (!wide_target.has_value()) return false;

  let const wide_link_path = path_to_wide(link_path, heap_allocator());

  return wide_link_path.has_value() &&
         CreateHardLinkW(wide_link_path->begin(), wide_target->begin(),
                         nullptr) != 0;
}

fn
make_fifo(StringView, u32) wontthrow -> bool
{
  SetLastError(ERROR_NOT_SUPPORTED);

  return false;
}

fn
make_device_node(StringView, u32, u32, u32) wontthrow -> bool
{
  SetLastError(ERROR_NOT_SUPPORTED);

  return false;
}

fn
touch_file_times(StringView path) wontthrow -> bool
{
  let const wide_path = path_to_wide(path, heap_allocator());

  if (!wide_path.has_value()) return false;

  HANDLE handle =
      CreateFileW(wide_path->begin(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ,
                  nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);

  if (handle == INVALID_HANDLE_VALUE) return false;

  FILETIME now;

  GetSystemTimeAsFileTime(&now);
  let const did_set = SetFileTime(handle, nullptr, &now, &now) != 0;
  let const error   = did_set ? ERROR_SUCCESS : GetLastError();

  CloseHandle(handle);
  if (!did_set) SetLastError(error);

  return did_set;
}

static fn
unix_time_to_file_time(i64       seconds,
                       u32       nanoseconds,
                       FILETIME &file_time) wontthrow -> bool
{
  constexpr i64 WINDOWS_TO_UNIX_EPOCH_SECONDS = 11644473600LL;
  let const     windows_seconds = seconds + WINDOWS_TO_UNIX_EPOCH_SECONDS;

  if (windows_seconds < 0) return false;

  ULARGE_INTEGER ticks{};

  ticks.QuadPart =
      static_cast<u64>(windows_seconds) * 10000000ULL + nanoseconds / 100ULL;
  file_time.dwLowDateTime  = ticks.LowPart;
  file_time.dwHighDateTime = ticks.HighPart;

  return true;
}

fn
set_file_times(StringView path, const file_time_values &times) wontthrow -> bool
{
  FILETIME access_file_time{};
  FILETIME modification_file_time{};

  if (!unix_time_to_file_time(times.access_time, times.access_nanoseconds,
                              access_file_time) ||
      !unix_time_to_file_time(times.modification_time,
                              times.modification_nanoseconds,
                              modification_file_time))
  {
    SetLastError(ERROR_INVALID_PARAMETER);

    return false;
  }

  let const wide_path = path_to_wide(path, heap_allocator());

  if (!wide_path.has_value()) return false;

  let const handle = open_path_for_query(
      wide_path->begin(), FILE_WRITE_ATTRIBUTES, FILE_FLAG_BACKUP_SEMANTICS);
  if (handle == INVALID_HANDLE_VALUE) return false;

  let const did_set = SetFileTime(handle, nullptr, &access_file_time,
                                  &modification_file_time) != 0;
  let const error   = did_set ? ERROR_SUCCESS : GetLastError();

  CloseHandle(handle);
  if (!did_set) SetLastError(error);

  return did_set;
}

fn
remove_directory(StringView path) wontthrow -> bool
{
  let const wide_path = path_to_wide(path, heap_allocator());

  return wide_path.has_value() && RemoveDirectoryW(wide_path->begin()) != 0;
}

static fn
report_tree_removal_failure(const tree_removal_hooks *hooks,
                            tree_removal_failure      failure,
                            StringView                path) throws -> void
{
  if (hooks == nullptr || hooks->report_failure == nullptr) {
    return;
  }

  let const error = GetLastError();

  hooks->report_failure(hooks->context, failure, path,
                        last_system_error_message().view());
  SetLastError(error);
}

static fn
remove_tree_entry(StringView                path,
                  BumpArena                &arena,
                  const tree_removal_hooks *hooks,
                  bool                     &is_kept) throws -> bool
{
  if (is_stack_nearly_exhausted()) {
    throw Error{"The directory tree at '" + path +
                "' is nested too deep to remove"};
  }

  let const level_mark = arena.mark();

  defer { arena.release(level_mark); };

  let const allocator         = bump_allocator(arena);
  let       entry_file_status = file_status{};
  let       entry             = tree_removal_entry{};

  entry.path = path;

  let const has_entry_hooks =
      hooks != nullptr &&
      (hooks->should_enter_directory != nullptr ||
       hooks->should_remove != nullptr || hooks->report_removed != nullptr);

  if (has_entry_hooks) {
    if (!stat_path(path, entry_file_status)) {
      report_tree_removal_failure(hooks, tree_removal_failure::Remove, path);

      return false;
    }

    entry.status = &entry_file_status;
    entry.is_write_protected =
        hooks->should_remove != nullptr && !path_is_writable(path);
  }

  let const do_apply_choice =
      [&](tree_removal_choice choice,
          bool                should_keep_parents) wontthrow -> Maybe<bool> {
    if (choice == tree_removal_choice::Keep) {
      if (should_keep_parents) is_kept = true;

      return true;
    }

    if (choice == tree_removal_choice::Fail) return false;

    return None;
  };

  let const do_choose_remove = [&]() throws -> tree_removal_choice {
    if (hooks == nullptr || hooks->should_remove == nullptr) {
      return tree_removal_choice::Proceed;
    }

    return hooks->should_remove(hooks->context, entry);
  };

  let const do_report_removed = [&]() throws -> void {
    if (hooks != nullptr && hooks->report_removed != nullptr) {
      hooks->report_removed(hooks->context, entry);
    }
  };

  let const attributes = path_attributes(path);

  if (attributes == INVALID_FILE_ATTRIBUTES ||
      (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
      (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
  {
    if (let const outcome = do_apply_choice(do_choose_remove(), false);
        outcome.has_value())
    {
      return *outcome;
    }

    if (remove_file(path)) {
      do_report_removed();

      return true;
    }

    report_tree_removal_failure(hooks, tree_removal_failure::Remove, path);

    return false;
  }

  let const wide_path = path_to_wide(path, allocator);

  if (!wide_path.has_value()) {
    report_tree_removal_failure(hooks, tree_removal_failure::Remove, path);

    return false;
  }

  HANDLE pinned_directory = CreateFileW(
      wide_path->begin(), FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);

  if (pinned_directory == INVALID_HANDLE_VALUE) {
    report_tree_removal_failure(hooks, tree_removal_failure::Remove, path);

    return false;
  }

  defer {
    if (pinned_directory != INVALID_HANDLE_VALUE) {
      CloseHandle(pinned_directory);
    }
  };

  BY_HANDLE_FILE_INFORMATION pinned_information{};

  if (GetFileInformationByHandle(pinned_directory, &pinned_information) == 0 ||
      (pinned_information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
      (pinned_information.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
  {
    if (hooks != nullptr && hooks->report_failure != nullptr) {
      hooks->report_failure(hooks->context, tree_removal_failure::Replaced,
                            path, {});
    }

    return false;
  }

  /* at this point: pinned_directory is open on a directory that is not a
     reparse point, and the defer closes it on every return. */
  let const entries = list_directory_typed(path, allocator);

  if (!entries.has_value()) {
    report_tree_removal_failure(hooks, tree_removal_failure::ReadDirectory,
                                path);

    return false;
  }

  entry.is_empty_directory = entries->is_empty();
  if (hooks != nullptr && hooks->should_enter_directory != nullptr) {
    if (let const outcome = do_apply_choice(
            hooks->should_enter_directory(hooks->context, entry), true);
        outcome.has_value())
    {
      return *outcome;
    }
  }

  bool did_succeed = true;

  for (let const &entry : *entries) {
    if (INTERRUPT_REQUESTED) return false;

    let const child_mark = arena.mark();

    defer { arena.release(child_mark); };

    let child = Path{path, allocator};

    child.append(entry.name.view());

    bool is_child_kept = false;

    if (!remove_tree_entry(child.view(), arena, hooks, is_child_kept)) {
      if (hooks == nullptr) return false;
      did_succeed = false;
    }

    if (is_child_kept) is_kept = true;
  }

  if (!did_succeed) return false;
  if (is_kept) return true;
  if (let const outcome = do_apply_choice(do_choose_remove(), false);
      outcome.has_value())
  {
    return *outcome;
  }

  CloseHandle(pinned_directory);
  pinned_directory = INVALID_HANDLE_VALUE;
  if (remove_directory(path)) {
    do_report_removed();

    return true;
  }

  report_tree_removal_failure(hooks, tree_removal_failure::Remove, path);

  return false;
}

fn
remove_tree(StringView                path,
            Allocator                 allocator,
            const tree_removal_hooks *hooks) throws -> bool
{
  unused(allocator);
  BumpArena arena{};
  bool      is_kept = false;

  return remove_tree_entry(path, arena, hooks, is_kept);
}

struct tree_walk_state
{
  const tree_walk_options &options;
  const tree_walk_hooks   &hooks;
  BumpArena                arena{};
  u64                      root_device_id{0};
};

/* memory: each level allocates its child list in walk.arena and releases it
           when the level returns.
   time:   one stat_path() call per entry and one list_directory_status() call
           per directory, O(entries) in the subtree. */
static fn
walk_tree_entry(tree_walk_state &walk,
                StringView       path,
                bool             is_operand) throws -> bool
{
  let const &options      = walk.options;
  let        entry_status = file_status{};

  if (is_stack_nearly_exhausted()) {
    throw Error{"The directory tree at '" + path +
                "' is nested too deep to walk"};
  }

  if (!stat_path(path, entry_status)) {
    walk.hooks.report_failure(
        walk.hooks.context,
        describe_tree_walk_failure(tree_walk_failure::Access, path,
                                   last_system_error_message().view())
            .view());

    return false;
  }

  let const entry =
      tree_walk_entry{-1,
                      nullptr,
                      path,
                      &entry_status,
                      is_operand,
                      options.is_one_file_system && !is_operand &&
                          entry_status.device_id != walk.root_device_id};
  bool did_succeed = walk.hooks.visit(walk.hooks.context, entry);

  if (INTERRUPT_REQUESTED || !options.is_recursive) {
    return did_succeed;
  }

  if (!did_succeed && !options.should_descend_after_failure) {
    return false;
  }

  let target_status = entry_status;

  if (file_type_letter(entry_status.mode) == 'l' &&
      !(is_operand && options.should_follow_operands &&
        stat_path_following(path, target_status)))
  {
    return did_succeed;
  }

  if (file_type_letter(target_status.mode) != 'd') return did_succeed;

  if (is_operand) {
    walk.root_device_id = target_status.device_id;
  } else if (options.is_one_file_system &&
             target_status.device_id != walk.root_device_id)
  {
    return did_succeed;
  }

  /* at this point: target_status describes a directory, and it is on the root
     device when is_one_file_system is set. */
  let      &arena      = walk.arena;
  let const level_mark = arena.mark();

  defer { arena.release(level_mark); };

  let const allocator = bump_allocator(arena);
  let const children  = list_directory_typed(path, allocator);

  if (!children.has_value()) {
    walk.hooks.report_failure(
        walk.hooks.context,
        describe_tree_walk_failure(tree_walk_failure::ReadDirectory, path,
                                   last_system_error_message().view())
            .view());

    return false;
  }

  for (let const &child : *children) {
    if (INTERRUPT_REQUESTED) return did_succeed;

    let const child_mark = arena.mark();

    defer { arena.release(child_mark); };

    let child_path = Path{path, allocator};

    child_path.append(child.name.view());
    if (!walk_tree_entry(walk, child_path.view(), false)) did_succeed = false;
  }

  return did_succeed;
}

fn
walk_tree(StringView               path,
          const tree_walk_options &options,
          const tree_walk_hooks   &hooks) throws -> bool
{
  let walk = tree_walk_state{options, hooks};

  return walk_tree_entry(walk, path, true);
}

/* A Windows mode change only toggles the read-only attribute, and ownership is
   not supported. */
fn
set_tree_entry_mode(const tree_walk_entry &entry, u32 mode) wontthrow -> bool
{
  return set_file_mode(entry.path, mode);
}

fn
set_tree_entry_owner(const tree_walk_entry &,
                     i64,
                     i64,
                     symlink_follow_mode) wontthrow -> bool
{
  SetLastError(ERROR_NOT_SUPPORTED);

  return false;
}

fn
remove_file(StringView path) wontthrow -> bool
{
  let const wide_path = path_to_wide(path, heap_allocator());

  if (!wide_path.has_value()) return false;
  if (DeleteFileW(wide_path->begin()) != 0) return true;

  let const error      = GetLastError();
  let const attributes = GetFileAttributesW(wide_path->begin());
  let const is_directory_link =
      attributes != INVALID_FILE_ATTRIBUTES &&
      (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
      (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;

  if (is_directory_link && RemoveDirectoryW(wide_path->begin()) != 0) {
    return true;
  }

  SetLastError(error);

  return false;
}

fn
rename_path(StringView from, StringView to) wontthrow -> bool
{
  let const wide_from = path_to_wide(from, heap_allocator());

  if (!wide_from.has_value()) return false;

  let const wide_to = path_to_wide(to, heap_allocator());

  if (!wide_to.has_value()) return false;

  if (MoveFileExW(wide_from->begin(), wide_to->begin(),
                  MOVEFILE_REPLACE_EXISTING) != 0)
    return true;

  if (GetLastError() == ERROR_NOT_SAME_DEVICE) errno = EXDEV;

  return false;
}

fn
create_symlink(StringView target,
               StringView link_path,
               StringView final_link_path) wontthrow -> bool
{
/* an older mingw SDK omits these flags, defined here when absent. */
#ifndef SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE
#define SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE 0x2
#endif
#ifndef SYMBOLIC_LINK_FLAG_DIRECTORY
#define SYMBOLIC_LINK_FLAG_DIRECTORY 0x1
#endif
  /* memory: two or three wide path buffers from heap_allocator(), freed on
             return.
     time:   O(path length) for the conversions and the slash loop, plus one
             GetFileAttributesW() call and one CreateSymbolicLinkW() call. */
  let wide_target = path_to_wide(target, heap_allocator());

  if (!wide_target.has_value()) return false;

  let const wide_link_path = path_to_wide(link_path, heap_allocator());

  if (!wide_link_path.has_value()) return false;

  /* a stored target with a forward slash cannot be resolved by the filesystem
     when the link is opened. */

  for (WCHAR *wide_character = wide_target->begin(); *wide_character != L'\0';
       ++wide_character)
  {
    if (*wide_character == L'/') *wide_character = L'\\';
  }

  /* a directory target needs the directory flag. the unprivileged flag avoids
     elevation on developer-mode Windows. */
  DWORD flags      = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
  DWORD attributes = INVALID_FILE_ATTRIBUTES;

  if (path_is_absolute(target) || path_is_drive_relative(target)) {
    attributes = GetFileAttributesW(wide_target->begin());
  } else {
    try {
      if (final_link_path.is_empty()) final_link_path = link_path;
      let probe_path = Path{final_link_path}.parent_or_current();

      if (path_is_drive_relative(final_link_path)) {
        let const resolved_link = resolve_drive_relative_path(final_link_path);

        if (!resolved_link.has_value()) return false;
        probe_path = resolved_link->parent_or_current();
      }

      probe_path.append(target);

      let const wide_probe = path_to_wide(probe_path.view(), heap_allocator());

      if (!wide_probe.has_value()) return false;
      attributes = GetFileAttributesW(wide_probe->begin());
    } catch (...) {
      SetLastError(ERROR_NOT_ENOUGH_MEMORY);

      return false;
    }
  }

  if (attributes != INVALID_FILE_ATTRIBUTES &&
      (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
  {
    flags |= SYMBOLIC_LINK_FLAG_DIRECTORY;
  }

  return CreateSymbolicLinkW(wide_link_path->begin(), wide_target->begin(),
                             flags) != 0;
}

fn
read_symlink(StringView path, Allocator allocator) wontthrow -> Maybe<String>
{
  /* memory: one wide path buffer from heap_allocator(), freed on return. the
             result string is allocated in allocator and owned by the caller.
     time:   O(path length + target length) for the conversions, plus one
             FSCTL_GET_REPARSE_POINT call that fills at most
             MAXIMUM_REPARSE_DATA_BUFFER_SIZE bytes. */
  struct symbolic_link_reparse_data
  {
    u32   tag;
    u16   data_length;
    u16   reserved;
    u16   substitute_name_offset;
    u16   substitute_name_length;
    u16   print_name_offset;
    u16   print_name_length;
    u32   flags;
    WCHAR path_buffer[1];
  };

  struct mount_point_reparse_data
  {
    u32   tag;
    u16   data_length;
    u16   reserved;
    u16   substitute_name_offset;
    u16   substitute_name_length;
    u16   print_name_offset;
    u16   print_name_length;
    WCHAR path_buffer[1];
  };

  let const wide_path = path_to_wide(path, heap_allocator());

  if (!wide_path.has_value()) return koshka::None;

  let const handle = open_path_for_query(wide_path->begin(), 0,
                                         FILE_FLAG_OPEN_REPARSE_POINT |
                                             FILE_FLAG_BACKUP_SEMANTICS);

  if (handle == INVALID_HANDLE_VALUE) return koshka::None;
  defer {
    let const error = GetLastError();

    CloseHandle(handle);
    SetLastError(error);
  };

  alignas(void *) u8 buffer[MAXIMUM_REPARSE_DATA_BUFFER_SIZE];
  DWORD              returned_byte_count = 0;

  if (DeviceIoControl(handle, FSCTL_GET_REPARSE_POINT, nullptr, 0, buffer,
                      sizeof(buffer), &returned_byte_count, nullptr) == FALSE)
  {
    return koshka::None;
  }

  const WCHAR *wide_target        = nullptr;
  usize        wide_target_length = 0;
  bool         is_substitute_name = false;

  let const do_select_target =
      [&](usize path_buffer_position, u16 data_length,
          u16 substitute_name_offset, u16 substitute_name_length,
          u16 print_name_offset, u16 print_name_length) -> bool {
    constexpr usize reparse_header_length = sizeof(u32) + sizeof(u16) * 2;

    if (returned_byte_count < path_buffer_position) {
      return false;
    }

    let const fixed_data_length = path_buffer_position - reparse_header_length;

    if (data_length < fixed_data_length ||
        reparse_header_length + data_length > returned_byte_count)
    {
      return false;
    }

    let const offset =
        print_name_length > 0 ? print_name_offset : substitute_name_offset;
    let const length =
        print_name_length > 0 ? print_name_length : substitute_name_length;
    let const path_buffer_length = data_length - fixed_data_length;

    if ((offset % sizeof(WCHAR)) != 0 || (length % sizeof(WCHAR)) != 0 ||
        offset > path_buffer_length || length > path_buffer_length - offset)
    {
      return false;
    }

    wide_target =
        reinterpret_cast<const WCHAR *>(buffer + path_buffer_position + offset);
    wide_target_length = length / sizeof(WCHAR);
    is_substitute_name = print_name_length == 0;

    return true;
  };

  if (returned_byte_count < sizeof(u32)) {
    SetLastError(ERROR_INVALID_DATA);

    return koshka::None;
  }

  let const tag              = *reinterpret_cast<const u32 *>(buffer);
  let const is_symbolic_link = tag == IO_REPARSE_TAG_SYMLINK;

  if (!is_symbolic_link && tag != IO_REPARSE_TAG_MOUNT_POINT) {
    SetLastError(ERROR_NOT_SUPPORTED);

    return koshka::None;
  }

  let const path_buffer_position =
      is_symbolic_link ? offsetof(symbolic_link_reparse_data, path_buffer)
                       : offsetof(mount_point_reparse_data, path_buffer);

  if (returned_byte_count < path_buffer_position) {
    SetLastError(ERROR_INVALID_DATA);

    return koshka::None;
  }

  /* both reparse layouts share the fields through print_name_length.
       path_buffer_position accounts for the symlink flags field. */
  let const *data = reinterpret_cast<const mount_point_reparse_data *>(buffer);

  if (!do_select_target(path_buffer_position, data->data_length,
                        data->substitute_name_offset,
                        data->substitute_name_length, data->print_name_offset,
                        data->print_name_length))
  {
    SetLastError(ERROR_INVALID_DATA);

    return koshka::None;
  }

  /* at this point: tag is a symlink or mount point tag, and wide_target
     points at wide_target_length characters inside buffer. */

  constexpr WCHAR UNC_NAMESPACE_PREFIX[] = L"\\??\\UNC\\";
  constexpr WCHAR NAMESPACE_PREFIX[]     = L"\\??\\";

  bool is_unc_target = false;
  if (is_substitute_name && wide_target_length >= 8 &&
      memcmp(wide_target, UNC_NAMESPACE_PREFIX, 8 * sizeof(WCHAR)) == 0)
  {
    wide_target += 8;
    wide_target_length -= 8;
    is_unc_target = true;
    /* e.g. substitute name \??\UNC\srv\share, wide_target_length 17 before
         the 8 character strip, then "srv\share" with wide_target_length 9,
         and the final result is \\srv\share */
  } else if (is_substitute_name && wide_target_length >= 4 &&
             memcmp(wide_target, NAMESPACE_PREFIX, 4 * sizeof(WCHAR)) == 0)
  {
    wide_target += 4;
    wide_target_length -= 4;
  }

  let target = wide_to_utf8(wide_target, wide_target_length, allocator);

  if (!target.has_value() || !is_unc_target) {
    return target;
  }

  let unc_target = String{allocator, "\\\\"};

  unc_target += target->view();

  return unc_target;
}

fn
stat_filesystem(StringView path, filesystem_status &status) wontthrow -> bool
{
  let const wide_path = path_to_wide(path, heap_allocator());

  if (!wide_path.has_value()) return false;
  if (GetFileAttributesW(wide_path->begin()) == INVALID_FILE_ATTRIBUTES)
    return false;

  wchar_t volume_root[MAX_PATH + 1]{};

  if (GetVolumePathNameW(wide_path->begin(), volume_root,
                         countof(volume_root)) == 0)
  {
    return false;
  }

  ULARGE_INTEGER available{};
  ULARGE_INTEGER total{};
  ULARGE_INTEGER free{};

  if (GetDiskFreeSpaceExW(volume_root, &available, &total, &free) == 0)
    return false;
  /* at this point: path exists, volume_root holds the root of its volume,
     and available, total, and free hold byte counts for that volume. */

  constexpr u64 block_size = 512;

  status.block_byte_count             = block_size;
  status.fundamental_block_byte_count = block_size;
  status.total_blocks                 = total.QuadPart / block_size;
  status.free_blocks                  = free.QuadPart / block_size;
  status.available_blocks             = available.QuadPart / block_size;

  wchar_t volume_name[MAX_PATH + 1]{};
  wchar_t filesystem_name[MAX_PATH + 1]{};
  DWORD   serial_number    = 0;
  DWORD   component_length = 0;
  DWORD   volume_flags     = 0;

  if (GetVolumeInformationW(volume_root, volume_name, MAX_PATH, &serial_number,
                            &component_length, &volume_flags, filesystem_name,
                            MAX_PATH) != 0)
  {
    status.name_max      = component_length;
    status.filesystem_id = serial_number;

    let const converted = wide_to_utf8(
        filesystem_name, static_cast<usize>(lstrlenW(filesystem_name)),
        heap_allocator());

    if (converted.has_value()) {
      let const name          = converted->view();
      let const copied_length = name.length < sizeof(status.type_name) - 1
                                    ? name.length
                                    : sizeof(status.type_name) - 1;

      for (usize index = 0; index < copied_length; index++)
        status.type_name[index] = name[index];
    }
  }

  return true;
}

pure fn
device_major(u64 device_id) wontthrow -> u32
{
  unused(device_id);

  return 0;
}

pure fn
device_minor(u64 device_id) wontthrow -> u32
{
  return static_cast<u32>(device_id);
}

static pure fn
drive_type_name(UINT drive_type) wontthrow -> StringView
{
  switch (drive_type) {
  case DRIVE_REMOVABLE: return "removable";
  case DRIVE_FIXED:     return "fixed";
  case DRIVE_REMOTE:    return "remote";
  case DRIVE_CDROM:     return "cdrom";
  case DRIVE_RAMDISK:   return "ramdisk";
  default:              break;
  }

  return "unknown";
}

fn
mounted_filesystems() throws -> ArrayList<mounted_filesystem>
{
  let       result = ArrayList<mounted_filesystem>{heap_allocator()};
  wchar_t   drives[512];
  let const length = GetLogicalDriveStringsW(countof(drives), drives);

  if (length == 0 || length >= countof(drives)) {
    return result;
  }

  /* e.g. drives = "C:\" <nul> "D:\" <nul> <nul>, length = 8 (no final nul)
       position 0: drive "C:\", drive_length 3, position becomes 4
       position 4: drive "D:\", drive_length 3, position becomes 8
       position 8: not less than length, loop ends */
  usize position = 0;

  while (position < length && drives[position] != L'\0') {
    let const drive_length = static_cast<usize>(lstrlenW(drives + position));
    let drive = wide_to_utf8(drives + position, drive_length, heap_allocator());

    if (!drive.has_value()) return result;

    let target = drive.take();

    let     filesystem_type = String{heap_allocator()};
    let     volume_name     = String{heap_allocator()};
    let     volume_uuid     = String{heap_allocator()};
    wchar_t volume_name_buffer[MAX_PATH + 1]{};
    wchar_t type_buffer[MAX_PATH + 1]{};

    if (GetVolumeInformationW(drives + position, volume_name_buffer,
                              countof(volume_name_buffer), nullptr, nullptr,
                              nullptr, type_buffer, countof(type_buffer)) != 0)
    {
      if (let const named = wide_to_utf8(
              type_buffer, static_cast<usize>(lstrlenW(type_buffer)),
              heap_allocator());
          named.has_value())
        filesystem_type = named->clone();
      if (let const named =
              wide_to_utf8(volume_name_buffer,
                           static_cast<usize>(lstrlenW(volume_name_buffer)),
                           heap_allocator());
          named.has_value())
        volume_name = named->clone();
    }

    wchar_t volume_path[MAX_PATH + 1]{};

    if (GetVolumeNameForVolumeMountPointW(drives + position, volume_path,
                                          countof(volume_path)) != 0)
    {
      let const volume_path_length = static_cast<usize>(lstrlenW(volume_path));
      usize     uuid_start         = 0;
      usize     uuid_end           = volume_path_length;

      for (usize index = 0; index < volume_path_length; index++) {
        if (volume_path[index] == L'{') uuid_start = index + 1;
        if (volume_path[index] == L'}') {
          uuid_end = index;
          break;
        }
      }

      if (uuid_start < uuid_end) {
        if (let const uuid =
                wide_to_utf8(volume_path + uuid_start, uuid_end - uuid_start,
                             heap_allocator());
            uuid.has_value())
          volume_uuid = uuid->clone();
      }
    }

    let const options = String{
        heap_allocator(), drive_type_name(GetDriveTypeW(drives + position))};

    result.push(mounted_filesystem{target.clone(), steal(target),
                                   steal(filesystem_type), steal(options),
                                   steal(volume_name), steal(volume_uuid)});
    position += drive_length + 1;
  }

  return result;
}

fn
find_mounted_filesystem(
    StringView                           path,
    const ArrayList<mounted_filesystem> &filesystems) throws
    -> Maybe<usize>
{
  let const subject = canonical_path(Path{path});
  if (!subject.has_value()) return None;
  let const wide_path = path_to_wide(subject->view(), heap_allocator());
  if (!wide_path.has_value()) return None;
  wchar_t root[MAX_PATH + 1]{};
  if (!GetVolumePathNameW(wide_path->begin(), root, countof(root))) return None;
  let const root_text = wide_to_utf8(root, lstrlenW(root), heap_allocator());
  if (!root_text.has_value()) return None;
  for (usize index = 0; index < filesystems.count(); ++index) {
    if (filesystems[index].target == *root_text) return index;
  }

  wchar_t volume[MAX_PATH + 1]{};
  if (!GetVolumeNameForVolumeMountPointW(root, volume, countof(volume)))
    return None;
  let const first = wcschr(volume, L'{');
  let const last  = wcsrchr(volume, L'}');
  if (first == nullptr || last == nullptr || last <= first) return None;
  let const uuid = wide_to_utf8(first + 1, static_cast<usize>(last - first - 1),
                                heap_allocator());
  if (!uuid.has_value()) return None;
  for (usize index = 0; index < filesystems.count(); ++index) {
    if (filesystems[index].volume_uuid == *uuid) return index;
  }
  return None;
}

fn
read_filesystem_integrity_evidence(
    const mounted_filesystem &filesystem) throws
    -> Maybe<filesystem_integrity_evidence>
{
  if (filesystem.type != "NTFS") return None;
  return read_filesystem_integrity_evidence(filesystem.target.view());
}

fn
read_filesystem_integrity_evidence(StringView path) throws
    -> Maybe<filesystem_integrity_evidence>
{
  let const wide_path = path_to_wide(path, heap_allocator());

  if (!wide_path.has_value()) return None;

  wchar_t volume_root[MAX_PATH + 1]{};

  if (GetVolumePathNameW(wide_path->begin(), volume_root,
                         countof(volume_root)) == 0)
  {
    return None;
  }

  wchar_t filesystem_name[MAX_PATH + 1]{};

  if (GetVolumeInformationW(volume_root, nullptr, 0, nullptr, nullptr, nullptr,
                            filesystem_name, countof(filesystem_name)) == 0 ||
      _wcsicmp(filesystem_name, L"NTFS") != 0)
  {
    return None;
  }

  wchar_t volume_path[MAX_PATH + 1]{};

  if (GetVolumeNameForVolumeMountPointW(volume_root, volume_path,
                                        countof(volume_path)) == 0)
  {
    return None;
  }

  let volume_path_length = static_cast<usize>(lstrlenW(volume_path));

  if (volume_path_length > 0 && volume_path[volume_path_length - 1] == L'\\') {
    volume_path[volume_path_length - 1] = L'\0';
  }

  let const volume = open_path_for_query(volume_path, 0, 0);

  if (volume == INVALID_HANDLE_VALUE) return None;
  defer { CloseHandle(volume); };

  ULONG flags               = 0;
  DWORD returned_byte_count = 0;

  if (DeviceIoControl(volume, FSCTL_IS_VOLUME_DIRTY, nullptr, 0, &flags,
                      sizeof(flags), &returned_byte_count, nullptr) == 0 ||
      returned_byte_count < sizeof(flags))
  {
    return None;
  }

  /* at this point: flags holds the dirty state of the NTFS volume that
     contains path. */
  filesystem_integrity_evidence evidence{
      filesystem_integrity_kind::NtfsDirtyFlag};

  evidence.is_dirty = (flags & VOLUME_IS_DIRTY) != 0;

  return evidence;
}

fn
verify_filesystem_integrity(StringView, u64) throws
    -> filesystem_verification_result
{
  return filesystem_verification_result::Unsupported;
}

fn
sync_filesystems() wontthrow -> bool
{
  /* memory: none. drives and volume_path are stack arrays.
     time:   one CreateFileW(), FlushFileBuffers(), and CloseHandle() per fixed
             drive. each FlushFileBuffers() call waits for the device. */
  wchar_t   drives[512];
  let const length = GetLogicalDriveStringsW(countof(drives), drives);

  if (length == 0 || length >= countof(drives)) {
    return false;
  }

  bool  was_any_flushed = false;
  usize position        = 0;

  while (position < length && drives[position] != L'\0') {
    let const drive_length = static_cast<usize>(lstrlenW(drives + position));

    if (GetDriveTypeW(drives + position) == DRIVE_FIXED && drive_length >= 2) {
      wchar_t   volume_path[8] = {L'\\', L'\\', L'.', L'\\', drives[position],
                                  L':',  L'\0'};
      let const volume         = CreateFileW(volume_path, GENERIC_WRITE,
                                             FILE_SHARE_READ | FILE_SHARE_WRITE,
                                             nullptr, OPEN_EXISTING, 0, nullptr);

      if (volume != INVALID_HANDLE_VALUE) {
        if (FlushFileBuffers(volume) != 0) was_any_flushed = true;

        CloseHandle(volume);
      }
    }

    position += drive_length + 1;
  }

  return was_any_flushed;
}

fn
sync_path(StringView path, sync_mode mode) wontthrow -> bool
{
  if (mode == sync_mode::Filesystem) {
    SetLastError(ERROR_NOT_SUPPORTED);
    return false;
  }

  let const wide_path = path_to_wide(path, heap_allocator());

  if (!wide_path.has_value()) return false;

  let const target = CreateFileW(
      wide_path->begin(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);

  if (target == INVALID_HANDLE_VALUE) return false;
  defer { CloseHandle(target); };

  return FlushFileBuffers(target) != 0;
}

fn
current_executable_path() wontthrow -> Maybe<String>
{
  /* memory: module_path holds up to 32768 wchar_t, freed on return. the result
             from wide_to_utf8() is owned by the caller.
     time:   at most 8 GetModuleFileNameW() calls, with capacities 260, 520,
             1040, 2080, 4160, 8320, 16640, and 32768 wchar_t. */
  ArrayList<wchar_t> module_path{heap_allocator()};
  DWORD              capacity = MAX_PATH;

  loop {
    module_path.reserve(capacity);

    let const module_path_length =
        GetModuleFileNameW(nullptr, module_path.begin(), capacity);

    if (module_path_length == 0) return None;
    if (module_path_length < capacity)
      return wide_to_utf8(module_path.begin(), module_path_length,
                                       heap_allocator());
    if (capacity >= 32768) return None;
    capacity = capacity > 16384 ? 32768 : capacity * 2;
  }
}

fn
stat_path(StringView path, file_status &status) wontthrow -> bool
{
  if (is_mapped_dev_null(path)) {
    status            = {};
    status.mode       = 0020666u;
    status.link_count = 1;

    return true;
  }

  let const wide_path = path_to_wide(path, heap_allocator());

  if (!wide_path.has_value()) return false;

  let const attributes = GetFileAttributesW(wide_path->begin());

  if (attributes == INVALID_FILE_ATTRIBUTES) return false;
  if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
    let const target = read_symlink(path, heap_allocator());

    if (!target.has_value()) return false;

    status.device_id                = 0;
    status.file_id                  = 0;
    status.has_file_identity        = false;
    status.mode                     = 0120000u | 0777u;
    status.link_count               = 1;
    status.owner_id                 = 0;
    status.group_id                 = 0;
    status.size                     = target->length();
    status.access_time              = 0;
    status.access_nanoseconds       = 0;
    status.modification_time        = 0;
    status.modification_nanoseconds = 0;
    status.change_time              = 0;
    status.change_nanoseconds       = 0;
    status.blocks                   = (status.size + 511) / 512;

    let const handle = open_path_for_query(wide_path->begin(), 0,
                                           FILE_FLAG_OPEN_REPARSE_POINT |
                                               FILE_FLAG_BACKUP_SEMANTICS);

    if (handle != INVALID_HANDLE_VALUE) {
      BY_HANDLE_FILE_INFORMATION identity{};

      if (GetFileInformationByHandle(handle, &identity)) {
        fill_file_identity(identity, status);
        status.link_count  = identity.nNumberOfLinks;
        status.access_time = filetime_unix_seconds(identity.ftLastAccessTime);
        status.access_nanoseconds =
            filetime_nanoseconds(identity.ftLastAccessTime);
        status.modification_time =
            filetime_unix_seconds(identity.ftLastWriteTime);
        status.modification_nanoseconds =
            filetime_nanoseconds(identity.ftLastWriteTime);
        status.change_time        = status.modification_time;
        status.change_nanoseconds = status.modification_nanoseconds;
      }

      CloseHandle(handle);
    }

    return true;
  }

  struct _stat64 info{};

  if (_wstat64(wide_path->begin(), &info) != 0) return false;
  /* at this point: wide_path is a valid path that _wstat64() accepted, info
     holds its stat data, and the path is not a reparse point. */
  status.device_id         = 0;
  status.file_id           = 0;
  status.has_file_identity = false;
  status.link_count        = static_cast<u64>(info.st_nlink);

  let const handle =
      open_path_for_query(wide_path->begin(), 0, FILE_FLAG_BACKUP_SEMANTICS);

  if (handle != INVALID_HANDLE_VALUE) {
    BY_HANDLE_FILE_INFORMATION identity{};
    if (GetFileInformationByHandle(handle, &identity)) {
      fill_file_identity(identity, status);
      status.link_count = identity.nNumberOfLinks;
    }
    CloseHandle(handle);
  }

  status.mode              = static_cast<u32>(info.st_mode);
  status.owner_id          = static_cast<u32>(info.st_uid);
  status.group_id          = static_cast<u32>(info.st_gid);
  status.size              = static_cast<u64>(info.st_size);
  status.access_time       = static_cast<i64>(info.st_atime);
  status.modification_time = static_cast<i64>(info.st_mtime);
  status.change_time       = status.modification_time;

  WIN32_FILE_ATTRIBUTE_DATA attribute_data{};

  if (GetFileAttributesExW(wide_path->begin(), GetFileExInfoStandard,
                           &attribute_data) != 0)
  {
    status.access_nanoseconds =
        filetime_nanoseconds(attribute_data.ftLastAccessTime);
    status.modification_nanoseconds =
        filetime_nanoseconds(attribute_data.ftLastWriteTime);
    status.change_nanoseconds = status.modification_nanoseconds;
  }

  /* Windows stat has no block count, so 512-byte blocks are derived from
     size. */
  status.blocks = (static_cast<u64>(info.st_size) + 511) / 512;

  return true;
}

fn
truncate_descriptor(os::descriptor fd, u64 byte_count) wontthrow -> bool
{
  LARGE_INTEGER position{};

  position.QuadPart = static_cast<LONGLONG>(byte_count);

  return SetFilePointerEx(fd, position, nullptr, FILE_BEGIN) != FALSE &&
         SetEndOfFile(fd) != FALSE;
}

fn
prepare_output_descriptor(descriptor input, descriptor output) wontthrow
    -> output_prepare_result
{
  if (input == output) return output_prepare_result::SameFile;
  SetLastError(ERROR_SUCCESS);
  let const input_type = GetFileType(input);
  if (input_type == FILE_TYPE_UNKNOWN && GetLastError() != ERROR_SUCCESS) {
    return output_prepare_result::Error;
  }
  SetLastError(ERROR_SUCCESS);
  let const output_type = GetFileType(output);
  if (output_type == FILE_TYPE_UNKNOWN && GetLastError() != ERROR_SUCCESS) {
    return output_prepare_result::Error;
  }
  if (input_type == FILE_TYPE_DISK && output_type == FILE_TYPE_DISK) {
    BY_HANDLE_FILE_INFORMATION source{}, target{};
    if (!GetFileInformationByHandle(input, &source) ||
        !GetFileInformationByHandle(output, &target))
    {
      return output_prepare_result::Error;
    }
    if (source.dwVolumeSerialNumber == target.dwVolumeSerialNumber &&
        source.nFileIndexHigh == target.nFileIndexHigh &&
        source.nFileIndexLow == target.nFileIndexLow)
    {
      return output_prepare_result::SameFile;
    }
  }
  if (output_type == FILE_TYPE_DISK && !truncate_descriptor(output, 0)) {
    return output_prepare_result::Error;
  }
  return output_prepare_result::Ready;
}

fn
stat_descriptor(os::descriptor fd, file_status &status) wontthrow -> bool
{
  BY_HANDLE_FILE_INFORMATION identity{};

  if (GetFileInformationByHandle(fd, &identity) == 0) return false;

  status = {};
  fill_file_identity(identity, status);
  status.link_count         = identity.nNumberOfLinks;
  status.access_time        = filetime_unix_seconds(identity.ftLastAccessTime);
  status.access_nanoseconds = filetime_nanoseconds(identity.ftLastAccessTime);
  status.modification_time  = filetime_unix_seconds(identity.ftLastWriteTime);
  status.modification_nanoseconds =
      filetime_nanoseconds(identity.ftLastWriteTime);
  status.change_time        = status.modification_time;
  status.change_nanoseconds = status.modification_nanoseconds;
  status.size =
      (static_cast<u64>(identity.nFileSizeHigh) << 32) | identity.nFileSizeLow;
  status.mode = (identity.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0
                    ? 0040000u
                    : 0100000u;

  return true;
}

fn
stat_path_following(StringView path, file_status &status) wontthrow -> bool
{
  let const resolved = canonical_path(Path{path});

  return resolved.has_value() && stat_path(resolved->text().view(), status);
}

namespace batch_internal {

static fn
execute_shared_positioned_file_operation(const batched_syscall  &operation,
                                         batched_syscall_result &result)
    wontthrow
    -> void
{
  LARGE_INTEGER zero{};
  LARGE_INTEGER saved_position{};

  if (SetFilePointerEx(BatchOperationAccess::get_descriptor(operation), zero,
                       &saved_position, FILE_CURRENT) == FALSE)
  {
    result.error_number = static_cast<i32>(GetLastError());

    return;
  }

  defer {
    let const was_restored =
        SetFilePointerEx(BatchOperationAccess::get_descriptor(operation),
                         saved_position, nullptr, FILE_BEGIN);
    if (was_restored == FALSE && result.error_number == 0) {
      result.error_number = static_cast<i32>(GetLastError());
    }
  };

  LARGE_INTEGER requested_position{};

  requested_position.QuadPart = static_cast<LONGLONG>(operation.byte_offset);
  if (SetFilePointerEx(BatchOperationAccess::get_descriptor(operation),
                       requested_position, nullptr, FILE_BEGIN) == FALSE)
  {
    result.error_number = static_cast<i32>(GetLastError());

    return;
  }

  /* at this point: the descriptor file pointer is at byte_offset, and the
     defer restores saved_position on return. */
  let const transferred =
      BatchOperationAccess::get_kind(operation) == batched_syscall_id::Read
          ? read_fd(BatchOperationAccess::get_descriptor(operation),
                    BatchOperationAccess::get_output_buffer(operation),
                    operation.byte_count)
          : write_fd(BatchOperationAccess::get_descriptor(operation),
                     BatchOperationAccess::get_input_buffer(operation),
                     operation.byte_count);

  if (transferred.has_value()) {
    result.transferred_byte_count = *transferred;

    return;
  }

  result.error_number = static_cast<i32>(GetLastError());
  if (result.error_number == 0) result.error_number = ERROR_GEN_FAILURE;
}

struct win32_batch_request
{
  OVERLAPPED control{};
  HANDLE     positioned_handle{INVALID_HANDLE_VALUE};
  bool       is_submitted{false};
};

static fn
close_win32_batch_request(win32_batch_request &request) wontthrow -> void
{
  if (request.control.hEvent != nullptr) {
    unused(CloseHandle(request.control.hEvent));
    request.control.hEvent = nullptr;
  }

  if (request.positioned_handle != INVALID_HANDLE_VALUE) {
    unused(CloseHandle(request.positioned_handle));
    request.positioned_handle = INVALID_HANDLE_VALUE;
  }

  request.is_submitted = false;
}

static fn
submit_positioned_file_operation(const batched_syscall  &operation,
                                 batched_syscall_result &result,
                                 win32_batch_request    &request) wontthrow -> void
{
  let const operation_kind = BatchOperationAccess::get_kind(operation);
  let const desired_access =
      operation_kind == batched_syscall_id::Read ? GENERIC_READ : GENERIC_WRITE;

  request.positioned_handle = ReOpenFile(
      BatchOperationAccess::get_descriptor(operation), desired_access,
      FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_FLAG_OVERLAPPED);
  if (request.positioned_handle == INVALID_HANDLE_VALUE) {
    execute_shared_positioned_file_operation(operation, result);

    return;
  }

  request.control.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (request.control.hEvent == nullptr) {
    close_win32_batch_request(request);
    execute_shared_positioned_file_operation(operation, result);

    return;
  }

  /* at this point: request owns positioned_handle and control.hEvent, and
     both are valid. */
  request.control.Offset = static_cast<DWORD>(operation.byte_offset & MAXDWORD);
  request.control.OffsetHigh = static_cast<DWORD>(operation.byte_offset >> 32);

  let const requested_byte_count = static_cast<DWORD>(operation.byte_count);
  let const was_started =
      operation_kind == batched_syscall_id::Read
          ? ReadFile(request.positioned_handle,
                     BatchOperationAccess::get_output_buffer(operation),
                     requested_byte_count, nullptr, &request.control)
          : WriteFile(request.positioned_handle,
                      BatchOperationAccess::get_input_buffer(operation),
                      requested_byte_count, nullptr, &request.control);

  if (was_started == FALSE) {
    let const error_number = GetLastError();

    if (error_number != ERROR_IO_PENDING) {
      if (operation_kind == batched_syscall_id::Read &&
          error_number == ERROR_HANDLE_EOF)
      {
        close_win32_batch_request(request);

        return;
      }

      result.error_number = static_cast<i32>(error_number);
      close_win32_batch_request(request);

      return;
    }
  }

  request.is_submitted = true;
}

enum class overlapped_wait_mode : u8
{
  DoNotWait,
  Wait,
};

static fn
finish_positioned_file_operation(const batched_syscall  &operation,
                                 batched_syscall_result &result,
                                 win32_batch_request    &request,
                                 overlapped_wait_mode    wait_mode)
    wontthrow -> void
{
  ASSERT(request.is_submitted);

  DWORD     transferred_byte_count = 0;
  let const should_wait =
      wait_mode == overlapped_wait_mode::Wait ? TRUE : FALSE;

  if (GetOverlappedResult(request.positioned_handle, &request.control,
                          &transferred_byte_count, should_wait) == FALSE)
  {
    let const error_number = GetLastError();

    if (BatchOperationAccess::get_kind(operation) == batched_syscall_id::Read &&
        error_number == ERROR_HANDLE_EOF)
    {
      close_win32_batch_request(request);

      return;
    }

    result.error_number = static_cast<i32>(error_number);
    close_win32_batch_request(request);

    return;
  }

  result.transferred_byte_count = transferred_byte_count;
  close_win32_batch_request(request);
}

static fn
execute_current_file_operation(const batched_syscall  &operation,
                               batched_syscall_result &result) wontthrow -> void
{
  let const transferred = write_fd(
      BatchOperationAccess::get_descriptor(operation),
      BatchOperationAccess::get_input_buffer(operation), operation.byte_count);

  if (transferred.has_value()) {
    result.transferred_byte_count = *transferred;

    return;
  }

  result.error_number = static_cast<i32>(GetLastError());
  if (result.error_number == 0) result.error_number = ERROR_GEN_FAILURE;
}

fn
execute_batch_operations(const batched_syscall  *operations,
                         usize                   operation_count,
                         batched_syscall_result *results) wontthrow -> void
{
  if (operation_count == 0 || operations == nullptr || results == nullptr) {
    return;
  }
  /* at this point: operations and results are non-null, and operation_count
     is not zero. */

  constexpr usize REQUEST_COUNT = MAXIMUM_WAIT_OBJECTS;

  let const do_mark_remaining = [&](usize first_index) wontthrow -> void {
    for (usize index = first_index; index < operation_count; index++)
      results[index] = {operations[index].request_id, 0,
                        ERROR_OPERATION_ABORTED};
  };

  usize operation_start = 0;

  while (operation_start < operation_count) {
    let const chunk_count = operation_count - operation_start > REQUEST_COUNT
                                ? REQUEST_COUNT
                                : operation_count - operation_start;
    win32_batch_request requests[REQUEST_COUNT]{};
    bool                was_interrupted = false;

    for (usize chunk_index = 0; chunk_index < chunk_count; chunk_index++) {
      let const operation_index = operation_start + chunk_index;

      if (INTERRUPT_REQUESTED) {
        do_mark_remaining(operation_index);
        was_interrupted = true;
        break;
      }

      let const &operation      = operations[operation_index];
      let       &result         = results[operation_index];
      let const  operation_kind = BatchOperationAccess::get_kind(operation);

      result = {operation.request_id, 0, 0};
      if (operation.byte_count > static_cast<usize>(MAXDWORD) ||
          operation.byte_offset > 0x7fffffffffffffffULL)
      {
        result.error_number = ERROR_INVALID_PARAMETER;
        continue;
      }

      switch (operation_kind) {
      case batched_syscall_id::Read:
      case batched_syscall_id::Write:
      case batched_syscall_id::WriteCurrent: {
        let const buffer =
            operation_kind == batched_syscall_id::Read
                ? BatchOperationAccess::get_output_buffer(operation)
                : BatchOperationAccess::get_input_buffer(operation);

        if (BatchOperationAccess::get_descriptor(operation) ==
                KOSH_INVALID_FD ||
            (buffer == nullptr && operation.byte_count != 0))
        {
          result.error_number = ERROR_INVALID_PARAMETER;
          continue;
        }

        if (operation_kind == batched_syscall_id::WriteCurrent) {
          execute_current_file_operation(operation, result);
        } else {
          submit_positioned_file_operation(operation, result,
                                           requests[chunk_index]);
        }
        break;
      }

      case batched_syscall_id::Exists:
        if (BatchOperationAccess::get_path(operation) == nullptr) {
          result.error_number = ERROR_INVALID_PARAMETER;
          continue;
        }

        result.is_existing = path_exists(
            BatchOperationAccess::get_path(operation)->text().view());
        break;

      case batched_syscall_id::Lstat:
      case batched_syscall_id::Stat:
        if (BatchOperationAccess::get_path(operation) == nullptr ||
            BatchOperationAccess::get_status(operation) == nullptr)
        {
          result.error_number = ERROR_INVALID_PARAMETER;
          continue;
        }

        SetLastError(ERROR_SUCCESS);
        if (!(operation_kind == batched_syscall_id::Lstat
                  ? stat_path(BatchOperationAccess::get_path(operation)
                                  ->text()
                                  .view(),
                              *BatchOperationAccess::get_status(operation))
                  : stat_path_following(
                        BatchOperationAccess::get_path(operation)
                            ->text()
                            .view(),
                        *BatchOperationAccess::get_status(operation))))
        {
          result.error_number = static_cast<i32>(GetLastError());
          if (result.error_number == 0) result.error_number = ERROR_GEN_FAILURE;
        }

        break;

      default: result.error_number = ERROR_INVALID_PARAMETER; break;
      }
    }

    let const do_cancel_outstanding = [&]() wontthrow -> void {
      for (usize chunk_index = 0; chunk_index < chunk_count; chunk_index++) {
        let &request = requests[chunk_index];

        if (!request.is_submitted) continue;

        unused(CancelIoEx(request.positioned_handle, &request.control));
      }
    };

    if (!was_interrupted && INTERRUPT_REQUESTED) {
      do_mark_remaining(operation_start + chunk_count);
      was_interrupted = true;
    }

    if (was_interrupted) do_cancel_outstanding();

    i32 wait_error_number = 0;

    loop {
      HANDLE completion_events[REQUEST_COUNT]{};
      usize  request_positions[REQUEST_COUNT]{};
      DWORD  event_count = 0;

      /* if only requests 2 and 7 are pending, wait slot 1 belongs to
         request 7. the OVERLAPPED records keep their original addresses. */
      for (usize chunk_index = 0; chunk_index < chunk_count; chunk_index++) {
        let const &request = requests[chunk_index];

        if (!request.is_submitted) continue;

        completion_events[event_count] = request.control.hEvent;
        request_positions[event_count] = chunk_index;
        event_count++;
      }

      if (event_count == 0) break;

      let const wait_result =
          WaitForMultipleObjects(event_count, completion_events, FALSE,
                                 was_interrupted ? INFINITE : 10);

      if (wait_result == WAIT_TIMEOUT) {
        if (!INTERRUPT_REQUESTED) continue;

        do_mark_remaining(operation_start + chunk_count);
        was_interrupted = true;
        do_cancel_outstanding();
        continue;
      }

      if (wait_result == WAIT_FAILED) {
        wait_error_number = static_cast<i32>(GetLastError());
        if (wait_error_number == 0) wait_error_number = ERROR_GEN_FAILURE;
        do_cancel_outstanding();
        break;
      }

      let const event_index = wait_result - WAIT_OBJECT_0;

      if (event_index >= event_count) {
        wait_error_number = ERROR_GEN_FAILURE;
        do_cancel_outstanding();
        break;
      }

      let const chunk_index     = request_positions[event_index];
      let const operation_index = operation_start + chunk_index;

      /* cancellation can race a successful transfer. the completed request
         owns the final byte count even after CancelIoEx() returns. */
      finish_positioned_file_operation(
          operations[operation_index], results[operation_index],
          requests[chunk_index], overlapped_wait_mode::DoNotWait);
    }

    if (wait_error_number != 0) {
      for (usize chunk_index = 0; chunk_index < chunk_count; chunk_index++) {
        let &request = requests[chunk_index];

        if (!request.is_submitted) continue;

        let const operation_index = operation_start + chunk_index;

        finish_positioned_file_operation(operations[operation_index],
                                         results[operation_index], request,
                                         overlapped_wait_mode::Wait);
        if (results[operation_index].error_number == ERROR_OPERATION_ABORTED)
          results[operation_index].error_number = wait_error_number;
      }
    }

    if (was_interrupted) return;
    operation_start += chunk_count;
  }
}

} // namespace batch_internal

fn
format_mode_string(u32 mode) throws -> String
{
  /* Windows stat exposes only the owner bits, mirrored across all three
     triplets. */
  let const is_readable   = (mode & 0000400u) != 0;
  let const is_writable   = (mode & 0000200u) != 0;
  let const is_executable = (mode & 0000100u) != 0;

  String result{heap_allocator()};

  result.push(file_type_letter(mode));

  for (usize triplet = 0; triplet < 3; triplet++) {
    result.push(is_readable ? 'r' : '-');
    result.push(is_writable ? 'w' : '-');
    result.push(is_executable ? 'x' : '-');
  }

  return result;
}

fn
file_type_letter(u32 mode) wontthrow -> char
{
  if ((mode & 0170000u) == 0120000u) return 'l';
  if ((mode & 0170000u) == 0020000u) return 'c';

  return (mode & 0040000u) != 0 ? 'd' : '-';
}

fn
uid_to_username(u32 uid) throws -> Maybe<String>
{
  if (uid != 0) return None;

  return process_owner_name(static_cast<u32>(get_current_process_id()), uid,
                            heap_allocator());
}

fn
gid_to_groupname(u32) throws -> Maybe<String>
{
  return koshka::None;
}

fn
username_to_uid(StringView username) throws -> Maybe<u32>
{
  let const current = get_current_user();

  if (current.has_value() && current->view() == username) {
    return 0;
  }

  return None;
}

fn
groupname_to_gid(StringView) throws -> Maybe<u32>
{
  return koshka::None;
}

} /* namespace os */

} /* namespace koshka */
