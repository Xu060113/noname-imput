#pragma once
#include "course_files.hpp"
#include <sstream>
#include <shobjidl.h>

namespace documents {
namespace fs = std::filesystem;
static HWND window, folderList, indexing, monitor, result, linkStatus;
static HANDLE indexJob;
static std::wstring lastResult, lastStatus;

inline fs::path stateDir() { return references::directory().parent_path(); }
inline fs::path runtime() { return fs::path(moduleDir(nullptr)) / L"Documents"; }
inline std::wstring quoted(const std::wstring &value) {
  // File paths cannot contain quotes. Double terminal backslashes before a closing quote.
  auto end = value.find_last_not_of(L'\\');
  size_t slashes = end == value.npos ? value.size() : value.size()-end-1;
  return L"\"" + value + std::wstring(slashes, L'\\') + L"\"";
}
inline std::wstring command(const std::wstring &mode) {
  return quoted((runtime()/L"pythonw.exe").wstring()) + L" -I " +
         quoted((runtime()/L"document_worker.py").wstring()) + L" " + mode;
}
inline HANDLE launch(std::wstring cmd) {
  STARTUPINFOW si{sizeof(si)};
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW((runtime()/L"pythonw.exe").c_str(), cmd.data(), nullptr, nullptr, FALSE,
                      CREATE_NO_WINDOW, nullptr, runtime().c_str(), &si, &pi)) return nullptr;
  CloseHandle(pi.hThread);
  return pi.hProcess;
}
inline DWORD setting(const wchar_t *name) {
  DWORD v=0, n=sizeof(v);
  RegGetValueW(HKEY_CURRENT_USER,L"Software\\Yuju",name,RRF_RT_REG_DWORD,nullptr,&v,&n);
  return v;
}
inline bool setFlag(const wchar_t *name, DWORD value) {
  return RegSetKeyValueW(HKEY_CURRENT_USER,L"Software\\Yuju",name,REG_DWORD,&value,sizeof(value)) == ERROR_SUCCESS;
}
inline bool setMonitor(bool on) {
  constexpr auto runKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
  auto cmd = command(L"watch");
  if (!on) {
    if (!setFlag(L"LinkReader", 0)) return false;
    RegDeleteKeyValueW(HKEY_CURRENT_USER,runKey,L"YujuLinkReader");
    return true;
  }
  if (RegSetKeyValueW(HKEY_CURRENT_USER,runKey,L"YujuLinkReader",REG_SZ,
                      cmd.c_str(),(DWORD)((cmd.size()+1)*sizeof(wchar_t))) != ERROR_SUCCESS) return false;
  if (setFlag(L"LinkReader", 1)) {
    auto p = launch(cmd);
    if (p) { CloseHandle(p); return true; }
  }
  setFlag(L"LinkReader", 0);
  RegDeleteKeyValueW(HKEY_CURRENT_USER,runKey,L"YujuLinkReader");
  return false;
}
inline nlohmann::json load(const wchar_t *name) {
  return nlohmann::json::parse(readTextFile((stateDir()/name).wstring()), nullptr, false);
}
inline void listFolder(const std::wstring &name) {
  if (!name.empty() && SendMessageW(folderList,LB_FINDSTRINGEXACT,-1,(LPARAM)name.c_str()) == LB_ERR)
    SendMessageW(folderList,LB_ADDSTRING,0,(LPARAM)name.c_str());
}
inline void showFolders() {
  SendMessageW(folderList,LB_RESETCONTENT,0,0);
  auto db=load(L"course_index.json");
  if (db.is_object() && db["folders"].is_array()) {
    for (const auto &s:db["folders"]) if (s.is_string()) listFolder(wide(s.get<std::string>()));
    SetWindowTextW(indexing,wide(db.value("status",std::string{})).c_str());
  } else {
    std::wistringstream old(wide(readTextFile((stateDir()/L"knowledge_folders.txt").wstring())));
    std::wstring line;
    while (std::getline(old,line)) if (!line.empty() && line[0]!=L'#') listFolder(line);
  }
}
inline void rebuild() {
  if (indexJob) return;
  auto cmd=command(L"index");
  int n=(int)SendMessageW(folderList,LB_GETCOUNT,0,0);
  for (int i=0;i<n;++i) {
    auto size=SendMessageW(folderList,LB_GETTEXTLEN,i,0);
    std::wstring text(size+1,L'\0');
    SendMessageW(folderList,LB_GETTEXT,i,(LPARAM)text.data());
    text.resize(size);
    cmd+=L" "+documents::quoted(text);
  }
  indexJob=launch(cmd);
  if (!indexJob) { showFolders(); SetWindowTextW(indexing,L"未能启动资料解析程序。"); return; }
  for (int id:{12,13,14}) EnableWindow(GetDlgItem(window,id),FALSE);
  SetWindowTextW(indexing,L"正在读取所选文件夹…");
}
inline void chooseFolder() {
  Microsoft::WRL::ComPtr<IFileOpenDialog> dialog;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&dialog)))) return;
  FILEOPENDIALOGOPTIONS options{};
  dialog->GetOptions(&options);
  dialog->SetOptions(options|FOS_PICKFOLDERS|FOS_FORCEFILESYSTEM|FOS_PATHMUSTEXIST);
  dialog->SetTitle(L"选择课程资料文件夹（包含子文件夹）");
  Microsoft::WRL::ComPtr<IShellItem> selected;
  PWSTR path=nullptr;
  if (SUCCEEDED(dialog->Show(window)) && SUCCEEDED(dialog->GetResult(&selected)) &&
      SUCCEEDED(selected->GetDisplayName(SIGDN_FILESYSPATH,&path))) {
    listFolder(path);
    CoTaskMemFree(path);
    rebuild();
  }
}
inline void refresh() {
  if (indexJob && WaitForSingleObject(indexJob,0)==WAIT_OBJECT_0) {
    DWORD code=1;
    GetExitCodeProcess(indexJob,&code);
    CloseHandle(indexJob); indexJob=nullptr;
    showFolders();
    if (code) {
      auto message=wide(readTextFile((stateDir()/L"course_status.txt").wstring()));
      SetWindowTextW(indexing,message.empty()?L"构建失败，请检查所选文件夹。":message.c_str());
    }
    for (int id:{12,13,14}) EnableWindow(GetDlgItem(window,id),TRUE);
  }
  auto status=wide(readTextFile((stateDir()/L"link_status.txt").wstring()));
  if (status!=lastStatus) { SetWindowTextW(linkStatus,status.c_str()); lastStatus=status; }
  WIN32_FILE_ATTRIBUTE_DATA attr{};
  static ULONGLONG shownStamp;
  ULARGE_INTEGER stamp{};
  if (GetFileAttributesExW((stateDir()/L"links.json").c_str(),GetFileExInfoStandard,&attr)) {
    stamp.HighPart=attr.ftLastWriteTime.dwHighDateTime; stamp.LowPart=attr.ftLastWriteTime.dwLowDateTime;
  }
  if (stamp.QuadPart!=shownStamp || lastResult.empty()) {
    auto doc=load(L"links.json");
    std::wstring text=L"尚无链接分析。";
    if (doc.is_object()) {
      text=wide(doc.value("updated",std::string{}))+L"\r\n";
      for (auto &s:doc["sources"]) if(s.is_string())text+=wide(s.get<std::string>())+L"\r\n";
      text+=L"\r\n"+wide(doc.value("analysis",std::string{}));
      for (auto &s:doc["errors"]) if(s.is_string())text+=L"\r\n"+wide(s.get<std::string>());
    }
    if (lastResult!=text) SetWindowTextW(result,text.c_str());
    lastResult=text; shownStamp=stamp.QuadPart;
  }
}
inline LRESULT CALLBACK panelProc(HWND w,UINT msg,WPARAM wp,LPARAM lp) {
  switch(msg) {
  case WM_CREATE:
    window=w;
    control(w,L"STATIC",L"课程文件夹（包含子文件夹）",0,0,16,14,450,22);
    folderList=control(w,L"LISTBOX",L"",WS_BORDER|WS_VSCROLL|WS_TABSTOP,11,16,42,338,84);
    control(w,L"BUTTON",L"选择文件夹…",WS_TABSTOP,12,362,42,98,25);
    control(w,L"BUTTON",L"移除所选",WS_TABSTOP,13,362,71,98,25);
    control(w,L"BUTTON",L"重新索引",WS_TABSTOP,14,362,100,98,25);
    indexing=control(w,L"STATIC",L"",0,0,16,131,448,35);
    monitor=control(w,L"BUTTON",L"复制链接时自动读取并分析",BS_AUTOCHECKBOX|WS_TABSTOP,15,16,172,380,26);
    SendMessageW(monitor,BM_SETCHECK,setting(L"LinkReader")?BST_CHECKED:BST_UNCHECKED,0);
    control(w,L"STATIC",L"开启 AI 后，公开链接的正文会发送给 DeepSeek。关闭设置窗口后仍可分析。",0,0,16,203,445,40);
    linkStatus=control(w,L"STATIC",L"最近一次链接分析",0,0,16,249,322,22);
    control(w,L"BUTTON",L"清除结果",WS_TABSTOP,16,362,243,98,25);
    result=control(w,L"EDIT",L"",ES_MULTILINE|ES_READONLY|ES_AUTOVSCROLL|WS_VSCROLL|WS_BORDER|WS_TABSTOP,17,16,275,445,177);
    lastResult.clear(); lastStatus.clear();
    showFolders();
    if (indexJob) {
      for (int id:{12,13,14}) EnableWindow(GetDlgItem(w,id),FALSE);
      SetWindowTextW(indexing,L"正在读取所选文件夹…");
    }
    refresh(); SetTimer(w,1,600,nullptr); return 0;
  case WM_TIMER: refresh(); return 0;
  case WM_COMMAND:
    switch(LOWORD(wp)) {
    case 12: chooseFolder(); return 0;
    case 13: {
      auto i=SendMessageW(folderList,LB_GETCURSEL,0,0);
      if (i!=LB_ERR) { SendMessageW(folderList,LB_DELETESTRING,i,0); rebuild(); }
      return 0;
    }
    case 14: rebuild(); return 0;
    case 15:
      if (!setMonitor(SendMessageW(monitor,BM_GETCHECK,0,0)==BST_CHECKED))
        MessageBoxW(w,L"未能更新链接分析开关。",L"语句拼音",MB_OK);
      SendMessageW(monitor,BM_SETCHECK,setting(L"LinkReader")?BST_CHECKED:BST_UNCHECKED,0); return 0;
    case 16:
      setFlag(L"LinkGeneration",setting(L"LinkGeneration")+1);
      DeleteFileW((stateDir()/L"links.json").c_str());
      DeleteFileW((stateDir()/L"link_status.txt").c_str()); refresh(); return 0;
    }
    break;
  case WM_DESTROY:
    KillTimer(w,1);
    window=nullptr; return 0;
  }
  return DefWindowProcW(w,msg,wp,lp);
}
inline void open(HWND owner) {
  if (window) { SetForegroundWindow(window); return; }
  WNDCLASSW c{}; c.hInstance=GetModuleHandleW(nullptr); c.lpfnWndProc=panelProc;
  c.lpszClassName=L"YujuDocuments"; c.hCursor=LoadCursorW(nullptr,IDC_ARROW);
  c.hbrBackground=(HBRUSH)(COLOR_BTNFACE+1); RegisterClassW(&c);
  CreateWindowW(c.lpszClassName,L"课程文件夹与链接分析",WS_OVERLAPPED|WS_CAPTION|WS_SYSMENU|WS_VISIBLE,
                CW_USEDEFAULT,CW_USEDEFAULT,scale(492),scale(510),owner,nullptr,c.hInstance,nullptr);
}
}
