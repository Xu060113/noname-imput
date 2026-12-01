#pragma once
#include "common.hpp"
#include <mutex>
#include <shlobj.h>

// Whole file as UTF-8 with CRLF turned into LF; empty if missing or over 16 MB.
inline std::string readTextFile(const std::wstring &path) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE |
                                                            FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE)
    return {};
  LARGE_INTEGER size{};
  std::string text;
  if (GetFileSizeEx(file, &size) && size.QuadPart > 0 &&
      size.QuadPart <= 16 * 1024 * 1024) {
    text.resize((size_t)size.QuadPart);
    DWORD read = 0;
    if (!ReadFile(file, text.data(), (DWORD)text.size(), &read, nullptr))
      read = 0;
    text.resize(read);
  }
  CloseHandle(file);
  if (text.rfind("\xEF\xBB\xBF", 0) == 0)
    text.erase(0, 3);
  std::string out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size(); i++)
    if (!(text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n'))
      out += text[i];
  return out;
}

// System message for file mode: all course text first (identical on every request, so
// DeepSeek can reuse its cache), then the rules. Knowledge comes from
// Scripts/build_knowledge.py in %LOCALAPPDATA%\Yuju; the rules file is installed next
// to this DLL and is the same file Scripts/test_knowledge_latency.py sends. The text is
// reloaded only when either file's write time changes. Empty when either file is missing.
inline std::string fileModeSystem() {
  static std::mutex lock;
  static std::string cached;
  static FILETIME knowledgeTime{}, rulesTime{};
  wchar_t local[MAX_PATH];
  if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local)))
    return {};
  std::wstring knowledgePath = std::wstring(local) + L"\\Yuju\\knowledge.txt";
  HMODULE owner = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(&fileModeSystem), &owner)) return {};
  std::wstring rulesPath = moduleDir(owner) + L"\\file_rules.txt";
  auto stamp = [](const std::wstring &path, FILETIME &out) {
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data))
      return false;
    out = data.ftLastWriteTime;
    return true;
  };
  FILETIME k{}, r{};
  if (!stamp(knowledgePath, k) || !stamp(rulesPath, r))
    return {};
  std::lock_guard<std::mutex> guard(lock);
  if (cached.empty() || CompareFileTime(&k, &knowledgeTime) ||
      CompareFileTime(&r, &rulesTime)) {
    std::string knowledge = readTextFile(knowledgePath), rules = readTextFile(rulesPath);
    if (knowledge.empty() || rules.empty())
      return {};
    cached = "<course_files>\n" + knowledge + "\n</course_files>\n" + rules;
    knowledgeTime = k;
    rulesTime = r;
  }
  return cached;
}
