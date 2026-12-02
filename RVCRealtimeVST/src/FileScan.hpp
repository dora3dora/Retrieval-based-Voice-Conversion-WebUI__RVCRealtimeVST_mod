/*******************************************************************************
** FileScan.hpp
**
** Helpers for the model / index folder browser: lists *.pth and *.index files
** inside a directory so they can be offered as a pick list in the UI.
** Header only, Windows only (same platform scope as the rest of the project).
*******************************************************************************/

#pragma once

#include <algorithm>
#include <cwctype>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace rvc {

/** Hard cap so a huge folder cannot produce an unusable list. */
constexpr int kMaxScannedFiles = 200;
/** how deep a recursive scan may go; RVC keeps weights and indexes only a level or two apart */
constexpr int kMaxScanDepth = 3;

inline std::string FileNameOf(const std::string& path)
{
  const std::size_t separator = path.find_last_of("\\/");
  return separator == std::string::npos ? path : path.substr(separator + 1);
}

inline std::string StripExtension(const std::string& name)
{
  const std::size_t dot = name.find_last_of('.');
  return dot == std::string::npos ? name : name.substr(0, dot);
}

inline std::wstring Utf8ToWide(const std::string& text)
{
  if (text.empty())
    return std::wstring();
  const int length = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
  std::wstring result(static_cast<std::size_t>(length), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), &result[0], length);
  return result;
}

inline std::string WideToUtf8(const std::wstring& text)
{
  if (text.empty())
    return std::string();
  const int length = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                                         nullptr, 0, nullptr, nullptr);
  std::string result(static_cast<std::size_t>(length), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                      &result[0], length, nullptr, nullptr);
  return result;
}

/** Lists the files directly inside directory whose extension matches extensionLower
    (a lower case extension without the dot, e.g. L"pth"). Results are sorted, full paths
    are UTF-8, subdirectories and hidden entries are skipped. */
inline std::vector<std::string> ScanDirectoryForExtension(const std::string& directory, const wchar_t* extensionLower)
{
  std::vector<std::string> results;

  std::string trimmed = directory;
  while (trimmed.size() > 3 && (trimmed.back() == '\\' || trimmed.back() == '/'))
    trimmed.pop_back();
  if (trimmed.empty())
    return results;

  std::wstring pattern = Utf8ToWide(trimmed);
  pattern += L"\\*";

  WIN32_FIND_DATAW data {};
  const HANDLE find = FindFirstFileW(pattern.c_str(), &data);
  if (find == INVALID_HANDLE_VALUE)
    return results;

  do {
    if ((data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
      continue;
    const std::wstring name(data.cFileName);
    const std::size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos || dot + 1 >= name.size())
      continue;
    std::wstring suffix = name.substr(dot + 1);
    for (wchar_t& ch : suffix)
      ch = static_cast<wchar_t>(towlower(ch));
    if (suffix != extensionLower)
      continue;
    results.push_back(trimmed + "\\" + WideToUtf8(name));
  } while (FindNextFileW(find, &data));
  FindClose(find);

  std::sort(results.begin(), results.end());
  if (results.size() > static_cast<std::size_t>(kMaxScannedFiles))
    results.resize(static_cast<std::size_t>(kMaxScannedFiles));
  return results;
}

/** Lists the sub folders of a directory as full UTF-8 paths (hidden and reparse points skipped). */
inline std::vector<std::string> ListSubDirectories(const std::string& directory)
{
  std::vector<std::string> folders;

  std::string trimmed = directory;
  while (trimmed.size() > 3 && (trimmed.back() == '\\' || trimmed.back() == '/'))
    trimmed.pop_back();
  if (trimmed.empty())
    return folders;

  std::wstring pattern = Utf8ToWide(trimmed);
  pattern += L"\\*";

  WIN32_FIND_DATAW data {};
  const HANDLE find = FindFirstFileW(pattern.c_str(), &data);
  if (find == INVALID_HANDLE_VALUE)
    return folders;

  do {
    if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
      continue;
    if ((data.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
      continue;
    const std::wstring name(data.cFileName);
    if (name == L"." || name == L"..")
      continue;
    folders.push_back(trimmed + "\\" + WideToUtf8(name));
  } while (FindNextFileW(find, &data));
  FindClose(find);

  std::sort(folders.begin(), folders.end());
  return folders;
}

/** Like ScanDirectoryForExtension but also searching inside sub folders up to kMaxScanDepth levels.
    RVC installs often keep the weight and the index in different sub folders, so this is used as a
    fallback when nothing was found in the chosen folder itself. */
inline std::vector<std::string> ScanDirectoryTreeForExtension(const std::string& directory, const wchar_t* extensionLower,
                                                              const int remainingDepth = kMaxScanDepth)
{
  std::vector<std::string> found = ScanDirectoryForExtension(directory, extensionLower);
  if (remainingDepth <= 0)
    return found;

  for (const auto& sub : ListSubDirectories(directory)) {
    if (found.size() >= static_cast<std::size_t>(kMaxScannedFiles))
      break;
    const std::vector<std::string> nested = ScanDirectoryTreeForExtension(sub, extensionLower, remainingDepth - 1);
    found.insert(found.end(), nested.begin(), nested.end());
  }

  std::sort(found.begin(), found.end());
  if (found.size() > static_cast<std::size_t>(kMaxScannedFiles))
    found.resize(static_cast<std::size_t>(kMaxScannedFiles));
  return found;
}


} // namespace rvc
