#pragma once
#include "common.hpp"
#include "vendor/json.hpp"
#include <mutex>
#include <ctime>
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

// Prefer the settings index to legacy knowledge.txt. Include the latest link excerpts
// and reuse the resulting system message until a source or the installed rules change.
inline std::string fileModeSystem(bool *loading = nullptr) {
  static std::mutex lock;
  static std::string cached;
  static FILETIME knowledgeTime{}, rulesTime{}, linksTime{};
  static bool previousGui = false;
  static long long loadingUntil = 0;
  wchar_t local[MAX_PATH];
  if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local)))
    return {};
  std::wstring knowledgePath = std::wstring(local) + L"\\Yuju\\knowledge.txt";
  std::wstring guiPath = std::wstring(local) + L"\\Yuju\\course_index.json";
  std::wstring linkPath = std::wstring(local) + L"\\Yuju\\links.json";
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
  FILETIME k{}, r{}, l{};
  bool gui = stamp(guiPath, k);
  if (!gui) stamp(knowledgePath, k);
  bool haveLinks = stamp(linkPath, l);
  if (!stamp(rulesPath, r))
    return {};
  std::lock_guard<std::mutex> guard(lock);
  if (cached.empty() || previousGui != gui || CompareFileTime(&l, &linksTime) || CompareFileTime(&k, &knowledgeTime) ||
      CompareFileTime(&r, &rulesTime)) {
    auto stored = [](const std::wstring &path, long long *until = nullptr) {
      auto doc = nlohmann::json::parse(readTextFile(path), nullptr, false);
      if (until && doc.is_object()) *until = doc.value("loading_until", 0LL);
      return doc.is_object() && doc.contains("knowledge") && doc["knowledge"].is_string()
          ? doc["knowledge"].get<std::string>() : std::string{};
    };
    std::string knowledge = gui ? stored(guiPath) : readTextFile(knowledgePath);
    loadingUntil = 0;
    if (haveLinks) {
      auto linked = stored(linkPath, &loadingUntil);
      if (!linked.empty()) knowledge += "\n" + linked;
    }
    std::string rules = readTextFile(rulesPath);
    if (rules.empty())
      return {};
    cached = "<course_files>\n" + knowledge + "\n</course_files>\n" + rules;
    knowledgeTime = k;
    previousGui = gui;
    linksTime = l;
    rulesTime = r;
  }
  if (loading && (*loading = loadingUntil > std::time(nullptr))) return {};
  return cached;
}
