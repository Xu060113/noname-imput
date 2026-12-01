#include "model.hpp"
#include "caret_context.hpp"
#include "rime_api.h"
#include <functional>
#include <initguid.h>
#include <inputscope.h>
#include <msctf.h>
#include <shlobj.h>

HMODULE module;
std::atomic<long> moduleUsers{0};
const GUID clsid = {0xc5f7c10d,
                    0xd14c,
                    0x4326,
                    {0x83, 0x3a, 0x45, 0x3c, 0xaf, 0x22, 0x17, 0xb4}};
const GUID profile = {0xdc966782,
                      0xf338,
                      0x49f6,
                      {0xb1, 0xf1, 0xf8, 0xac, 0x41, 0xa7, 0x3e, 0x55}};
const wchar_t *comKey = L"CLSID\\{C5F7C10D-D14C-4326-833A-453CAF2217B4}";
static RimeApi *rime() {
  static RimeApi *api = []() -> RimeApi * {
    auto base = moduleDir(module);
    HMODULE lib = LoadLibraryExW((base + L"\\rime.dll").c_str(), nullptr,
                                 LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                                     LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!lib)
      return nullptr;
    auto get = (decltype(&rime_get_api))GetProcAddress(lib, "rime_get_api");
    if (!get)
      return nullptr;
    auto r = get();
    wchar_t local[MAX_PATH];
    if (FAILED(
            SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local)))
      return nullptr;
    std::wstring dir = std::wstring(local) + L"\\Yuju\\Rime";
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    static std::string shared = utf8(base + L"\\Rime"), user = utf8(dir);
    RIME_STRUCT(RimeTraits, t);
    t.shared_data_dir = shared.c_str();
    t.user_data_dir = user.c_str();
    t.app_name = "rime.yuju";
    t.distribution_code_name = "yuju";
    t.distribution_version = "1.0";
    t.log_dir = "";
    t.min_log_level = 2;
    // The engine and its background workers live for the host process lifetime.
    HMODULE pinned;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&rime), &pinned);
    r->setup(&t);
    r->initialize(&t);
    return r;
  }();
  return api;
}

class Edit final : public ITfEditSession {
  ULONG refs = 1;
  std::function<void(TfEditCookie)> action;

public:
  explicit Edit(std::function<void(TfEditCookie)> f) : action(std::move(f)) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **p) override {
    if (!p)
      return E_POINTER;
    *p = nullptr;
    if (id != IID_IUnknown && id != IID_ITfEditSession)
      return E_NOINTERFACE;
    *p = static_cast<ITfEditSession *>(this);
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    auto n = --refs;
    if (!n)
      delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE DoEditSession(TfEditCookie ec) override {
    action(ec);
    return S_OK;
  }
};

class Service final : public ITfTextInputProcessor,
                      public ITfKeyEventSink,
                      public ITfThreadMgrEventSink {
  ULONG refs = 1;
  ITfThreadMgr *manager = nullptr;
  TfClientId id = 0;
  DWORD cookie = TF_INVALID_COOKIE;
  ITfContext *context = nullptr;
  ITfRange *anchor = nullptr;
  HWND popup = nullptr;
  WPARAM selectionKey = 0;
  RimeSessionId ime = 0;
  bool restricted = false;
  std::wstring prior, raw, question, accepted;
  std::wstring lastAccepted;
  size_t requestStart = 0;
  ULONGLONG verifyCommitUntil = 0;
  std::string mode, replyLanguage;
  LengthLimits limits;
  std::vector<std::wstring> words;
  std::vector<int> candidateEdges;
  int pressedCandidate = -1;
  std::wstring pressedWord;
  std::shared_ptr<Stream> stream;
  ULONGLONG due = 0;
  bool fileMode = false; // this question carries the course files
  // Ctrl+V seen: after the pause, read the clipboard and ask about the pasted text.
  ITfContext *pasteContext = nullptr;
  ULONGLONG pasteDue = 0;
  ULONGLONG pasteDeadline = 0;
  unsigned long long readGeneration = 0;
  bool readPending = false;
  HHOOK pasteHook = nullptr;
  inline static thread_local HWND pasteWindow = nullptr;
  static constexpr size_t maxPaste = 2000;
  static bool pasteShortcut(WPARAM key) {
    return GetKeyState(VK_MENU) >= 0 && GetKeyState(VK_LWIN) >= 0 && GetKeyState(VK_RWIN) >= 0 &&
           ((key == 'V' && GetKeyState(VK_CONTROL) < 0) ||
            (key == VK_INSERT && GetKeyState(VK_SHIFT) < 0 && GetKeyState(VK_CONTROL) >= 0));
  }
  static LRESULT CALLBACK onThreadMessage(int code, WPARAM removed, LPARAM data) {
    if (code == HC_ACTION && removed == PM_REMOVE && pasteWindow) {
      const auto &msg = *reinterpret_cast<const MSG *>(data);
      if (msg.message == WM_KEYDOWN && pasteShortcut(msg.wParam))
        PostMessageW(pasteWindow, WM_APP + 3, (WPARAM)GetFocus(), 0);
    }
    return CallNextHookEx(nullptr, code, removed, data);
  }
  static LRESULT CALLBACK windowProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    auto self = (Service *)GetWindowLongPtrW(w, GWLP_USERDATA);
    if (msg == WM_NCCREATE) {
      self = (Service *)((CREATESTRUCTW *)lp)->lpCreateParams;
      SetWindowLongPtrW(w, GWLP_USERDATA, (LONG_PTR)self);
    }
    if (msg == WM_TIMER && wp == 1 && self) {
      if (self->due || self->stream || self->pasteDue)
        self->poll();
      return 0;
    }
    if (msg == WM_APP + 1 && self) {
      self->refreshPopup();
      return 0;
    }
    if (msg == WM_APP + 2 && self) {
      if (self->stream)
        self->poll();
      return 0;
    }
    if (msg == WM_APP + 3 && self) {
      if (wp && (HWND)wp == GetFocus() && !self->pasteDue) {
        ITfDocumentMgr *doc = nullptr;
        ITfContext *ctx = nullptr;
        if (SUCCEEDED(self->manager->GetFocus(&doc)) && doc) doc->GetTop(&ctx);
        if (ctx) self->notePaste(ctx);
        release(ctx);
        release(doc);
      }
      return 0;
    }
    if (msg == WM_MOUSEACTIVATE)
      return MA_NOACTIVATE;
    if (self && msg == WM_LBUTTONDOWN) {
      int i = self->candidateAt(lp);
      if (i >= 0) {
        self->pressedCandidate = i;
        self->pressedWord = self->words[i];
        SetCapture(w);
      }
      return 0;
    }
    if (self && msg == WM_LBUTTONUP) {
      int i = self->candidateAt(lp);
      bool choose = i >= 0 && i == self->pressedCandidate &&
                    self->words[i] == self->pressedWord && GetCapture() == w;
      if (GetCapture() == w)
        ReleaseCapture();
      if (choose)
        self->clickCandidate(i);
      return 0;
    }
    if (self && msg == WM_CAPTURECHANGED)
      self->pressedCandidate = -1;
    if (msg == WM_PAINT) {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(w, &ps);
      FillRect(dc, &ps.rcPaint, GetSysColorBrush(COLOR_INFOBK));
      SetTextColor(dc, GetSysColor(COLOR_INFOTEXT));
      SetBkMode(dc, TRANSPARENT);
      auto old = SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
      wchar_t buf[1024];
      GetWindowTextW(w, buf, 1024);
      RECT rect;
      GetClientRect(w, &rect);
      rect.left += 8;
      DrawTextW(dc, buf, -1, &rect, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
      SelectObject(dc, old);
      EndPaint(w, &ps);
      return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
  }
  void clearPrediction() {
    pressedCandidate = -1;
    candidateEdges.clear();
    if (stream)
      stream->cancelled = true;
    stream.reset();
    due = 0;
    words.clear();
    question.clear();
    accepted.clear();
    lastAccepted.clear();
    requestStart = 0;
    verifyCommitUntil = 0;
    mode.clear();
    fileMode = false;
    replyLanguage.clear();
    if (popup) {
      KillTimer(popup, 1);
      ShowWindow(popup, SW_HIDE);
    }
  }
  void clearAll() {
    ++readGeneration;
    readPending = false;
    selectionKey = 0;
    pasteDue = 0;
    release(pasteContext);
    clearPrediction();
    release(anchor);
    release(context);
    if (ime)
      rime()->clear_composition(ime);
    raw.clear();
    prior.clear();
  }
  bool edit(ITfContext *ctx, DWORD access,
            std::function<void(TfEditCookie)> f) {
    auto session = new Edit(std::move(f));
    HRESULT hr = E_FAIL;
    auto request =
        ctx->RequestEditSession(id, session, TF_ES_SYNC | access, &hr);
    session->Release();
    return SUCCEEDED(request) && hr == S_OK;
  }
  // Timer callbacks run outside a key edit session. Some stores defer their read lock.
  void timerRead(ITfContext *ctx, std::function<void(TfEditCookie)> action) {
    if (readPending) return;
    readPending = true;
    auto generation = readGeneration;
    AddRef();
    ctx->AddRef();
    std::shared_ptr<Service> owner(this, [](Service *s) { s->Release(); });
    std::shared_ptr<ITfContext> target(ctx, [](ITfContext *c) { c->Release(); });
    auto session = new Edit([owner, target, generation, action = std::move(action)](TfEditCookie ec) {
      if (owner->readGeneration != generation) return;
      owner->readPending = false;
      if (target.get() == owner->context || target.get() == owner->pasteContext) action(ec);
    });
    HRESULT reply = E_FAIL;
    auto hr = ctx->RequestEditSession(id, session, TF_ES_ASYNCDONTCARE | TF_ES_READ, &reply);
    if ((FAILED(hr) || FAILED(reply)) && readGeneration == generation) readPending = false;
    session->Release();
  }
  bool secure(ITfContext *ctx, ITfRange *range, TfEditCookie ec) {
    if (restricted)
      return true;
    HWND focus = GetFocus();
    wchar_t name[40] = {};
    GetClassNameW(focus, name, 40);
    if ((!_wcsicmp(name, L"Edit") || wcsstr(name, L"RichEdit")) &&
        (GetWindowLongPtrW(focus, GWL_STYLE) & ES_PASSWORD))
      return true;
    ITfReadOnlyProperty *prop = nullptr;
    if (FAILED(ctx->GetAppProperty(GUID_PROP_INPUTSCOPE, &prop)))
      return false;
    VARIANT v;
    VariantInit(&v);
    bool blocked = false;
    if (SUCCEEDED(prop->GetValue(ec, range, &v)) && v.vt == VT_UNKNOWN &&
        v.punkVal) {
      ITfInputScope *scope = nullptr;
      if (SUCCEEDED(
              v.punkVal->QueryInterface(IID_ITfInputScope, (void **)&scope))) {
        InputScope *list = nullptr;
        UINT size = 0;
        if (SUCCEEDED(scope->GetInputScopes(&list, &size))) {
          for (UINT i = 0; i < size; i++)
            if (list[i] == IS_PASSWORD || list[i] == IS_PRIVATE ||
                list[i] == IS_NUMERIC_PASSWORD || list[i] == IS_NUMERIC_PIN ||
                list[i] == IS_ALPHANUMERIC_PIN ||
                list[i] == IS_ALPHANUMERIC_PIN_SET)
              blocked = true;
          CoTaskMemFree(list);
        }
        scope->Release();
      }
    }
    VariantClear(&v);
    prop->Release();
    return blocked;
  }
  std::optional<bool> sameCaret(ITfRange *sel, TfEditCookie ec) {
    BOOL same = FALSE, empty = FALSE;
    if (!anchor)
      return false;
    if (FAILED(sel->IsEmpty(ec, &empty)) ||
        FAILED(sel->IsEqualStart(ec, anchor, TF_ANCHOR_START, &same)))
      return std::nullopt;
    if (!empty)
      return false;
    if (prior.empty())
      return same != FALSE;
    ITfRange *tail = nullptr;
    if (FAILED(sel->Clone(&tail)))
      return std::nullopt;
    LONG moved = 0;
    wchar_t text[32];
    ULONG read = 0;
    bool ok = SUCCEEDED(tail->ShiftStart(ec, -32, &moved, nullptr)) &&
              SUCCEEDED(tail->GetText(ec, 0, text, 32, &read));
    tail->Release();
    if (!ok)
      return std::nullopt;
    if (matchesCaretText(prior, std::wstring(text, read))) {
      if (same)
        return true;
      if (verifyCommitUntil > GetTickCount64()) {
        track(context, sel);
        return true;
      }
    }
    if (verifyCommitUntil > GetTickCount64())
      return std::nullopt;
    return false;
  }
  void track(ITfContext *ctx, ITfRange *sel) {
    if (context != ctx) {
      release(context);
      context = ctx;
      ctx->AddRef();
    }
    release(anchor);
    sel->Clone(&anchor);
  }
  int candidateAt(LPARAM point) const {
    POINT p{(short)LOWORD(point), (short)HIWORD(point)};
    RECT bounds{};
    GetClientRect(popup, &bounds);
    if (!PtInRect(&bounds, p) || candidateEdges.size() != words.size() + 1)
      return -1;
    for (size_t i = 0; i < words.size(); ++i)
      if (p.x >= candidateEdges[i] && p.x < candidateEdges[i + 1])
        return static_cast<int>(i);
    return -1;
  }
  void clickCandidate(int index) {
    ITfDocumentMgr *doc = nullptr;
    ITfContext *ctx = nullptr;
    if (SUCCEEDED(manager->GetFocus(&doc)) && doc)
      doc->GetTop(&ctx);
    release(doc);
    if (ctx && ctx == context) {
      edit(ctx, TF_ES_READWRITE, [&](TfEditCookie ec) {
        TF_SELECTION sel{};
        ULONG count = 0;
        if (SUCCEEDED(ctx->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &sel, &count)) && count) {
          if (ctx == context && sameCaret(sel.range, ec) == true)
            key(ctx, sel.range, ec, '1' + index, 0);
          sel.range->Release();
        }
      });
    }
    release(ctx);
  }
  void paint(ITfRange *sel, TfEditCookie ec) {
    if (!popup || (raw.empty() && words.empty())) {
      if (popup)
        ShowWindow(popup, SW_HIDE);
      return;
    }
    ITfContextView *view = nullptr;
    RECT rect{};
    BOOL clipped = FALSE;
    if (FAILED(context->GetActiveView(&view)))
      return;
    auto ok = view->GetTextExt(ec, sel, &rect, &clipped);
    view->Release();
    if (FAILED(ok) || clipped) {
      ShowWindow(popup, SW_HIDE);
      return;
    }
    HDC dc = GetDC(popup);
    auto old = SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
    std::wstring label = raw;
    SIZE size{};
    GetTextExtentPoint32W(dc, label.c_str(), (int)label.size(), &size);
    candidateEdges = {8 + size.cx};
    for (size_t i = 0; i < words.size(); ++i) {
      label += L"   " + std::to_wstring(i + 1) + L" " + words[i];
      GetTextExtentPoint32W(dc, label.c_str(), (int)label.size(), &size);
      candidateEdges.push_back(8 + size.cx);
    }
    SelectObject(dc, old);
    ReleaseDC(popup, dc);
    MONITORINFO monitor{sizeof(MONITORINFO)};
    GetMonitorInfoW(MonitorFromRect(&rect, MONITOR_DEFAULTTONEAREST), &monitor);
    int width = size.cx + 20, height = size.cy + 14;
    int x = std::max(monitor.rcWork.left,
                     std::min(rect.left, monitor.rcWork.right - width));
    int y = rect.bottom + height <= monitor.rcWork.bottom ? rect.bottom
                                                          : rect.top - height;
    SetWindowTextW(popup, label.c_str());
    SetWindowPos(popup, HWND_TOPMOST, x, y, width, height,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(popup, nullptr, TRUE);
  }
  void refreshPopup() {
    if (!context || (raw.empty() && words.empty()))
      return;
    auto ctx = context;
    ctx->AddRef();
    edit(ctx, TF_ES_READ, [&](TfEditCookie ec) {
      TF_SELECTION sel{};
      ULONG count = 0;
      if (SUCCEEDED(ctx->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &sel, &count)) && count) {
        if (ctx == context)
          paint(sel.range, ec);
        sel.range->Release();
      }
    });
    ctx->Release();
  }
  void schedulePaint() {
    if (raw.empty() && words.empty())
      ShowWindow(popup, SW_HIDE);
    else
      PostMessageW(popup, WM_APP + 1, 0, 0);
  }
  bool insert(ITfContext *ctx, ITfRange *&sel, TfEditCookie ec,
              const std::wstring &s) {
    ITfInsertAtSelection *inserter = nullptr;
    if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&inserter))))
      return false;
    ITfRange *inserted = nullptr;
    // Rime and AI candidates are already confirmed. Starting a composition
    // here can cause a web editor to apply a multiline candidate twice.
    HRESULT hr = inserter->InsertTextAtSelection(ec, TF_IAS_NO_DEFAULT_COMPOSITION,
                                                s.data(), (LONG)s.size(), &inserted);
    inserter->Release();
    if (FAILED(hr) || !inserted)
      return false;
    // Use the text store's post-insertion range. An empty pre-edit range
    // can remain before the new paragraph in RichEdit.
    if (FAILED(inserted->Collapse(ec, TF_ANCHOR_END))) {
      inserted->Release();
      return false;
    }
    sel->Release();
    sel = inserted;
    TF_SELECTION cursor{sel, {TF_AE_NONE, FALSE}};
    if (FAILED(ctx->SetSelection(ec, 1, &cursor)))
      return false;
    prior += s;
    if (prior.size() > 512)
      prior.erase(0, prior.size() - 512);
    track(ctx, sel);
    verifyCommitUntil = GetTickCount64() + 500;
    return true;
  }
  // Called after clearAll() for a key this service lets through. Ctrl+V (also with
  // Shift) starts the paste question timer; the application does the pasting itself.
  void notePaste(ITfContext *ctx) {
    if (restricted || !ime || !popup || !aiEnabled()) return;
    clearAll();
    pasteContext = ctx;
    ctx->AddRef();
    pasteDue = GetTickCount64() + 600;
    pasteDeadline = pasteDue + 2400;
    SetTimer(popup, 1, 75, nullptr);
  }
  std::wstring clipboardText() {
    std::wstring text;
    if (!OpenClipboard(popup))
      return text;
    if (HANDLE data = GetClipboardData(CF_UNICODETEXT)) {
      if (auto p = (const wchar_t *)GlobalLock(data)) {
        size_t limit = std::min<size_t>(GlobalSize(data) / sizeof(wchar_t), maxPaste * 2 + 1);
        text.assign(p, wcsnlen(p, limit));
        GlobalUnlock(data);
      }
    }
    CloseClipboard();
    return text;
  }
  // Up to `count` characters immediately before the start of the selection.
  std::wstring textBefore(ITfRange *sel, TfEditCookie ec, LONG count) {
    std::wstring text;
    ITfRange *range = nullptr;
    LONG moved = 0;
    if (FAILED(sel->Clone(&range)))
      return text;
    range->Collapse(ec, TF_ANCHOR_START);
    if (SUCCEEDED(range->ShiftStart(ec, -count, &moved, nullptr)) && moved < 0) {
      std::vector<wchar_t> buffer((size_t)-moved);
      ULONG read = 0;
      if (SUCCEEDED(range->GetText(ec, 0, buffer.data(), (ULONG)buffer.size(), &read)))
        text.assign(buffer.data(), read);
    }
    range->Release();
    return text;
  }
  static std::wstring newlinesAsLf(std::wstring s) {
    std::wstring out;
    for (size_t i = 0; i < s.size(); i++) {
      if (s[i] == L'\r') {
        out += L'\n';
        if (i + 1 < s.size() && s[i + 1] == L'\n')
          i++;
      } else
        out += s[i];
    }
    return out;
  }
  // The pause after Ctrl+V is over: if the clipboard text (English, at most 2000
  // characters) sits right before the caret, ask about it with the course files.
  void startPasteQuestion() {
    ITfContext *ctx = pasteContext;
    ITfDocumentMgr *doc = nullptr;
    ITfContext *focused = nullptr;
    if (SUCCEEDED(manager->GetFocus(&doc)) && doc) {
      doc->GetTop(&focused);
      doc->Release();
    }
    bool active = ctx && focused == ctx;
    release(focused);
    if (!active || !aiEnabled() || GetTickCount64() > pasteDeadline) {
      clearAll();
      return;
    }
    timerRead(ctx, [this, ctx](TfEditCookie ec) {
      if (ctx != pasteContext || GetTickCount64() > pasteDeadline || !aiEnabled()) return;
      TF_SELECTION sel{};
      ULONG count = 0;
      if (FAILED(ctx->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &sel, &count)) ||
          !count)
        return;
      BOOL empty = FALSE;
      if (!secure(ctx, sel.range, ec) && SUCCEEDED(sel.range->IsEmpty(ec, &empty)) &&
          empty) {
        auto clip = newlinesAsLf(clipboardText());
        if (clip.size() > maxPaste || hasHan(clip) || !hasEnglishLetter(clip) ||
            FindStringOrdinal(FIND_FROMSTART, clip.c_str(), -1, L"http://", -1, TRUE) >= 0 ||
            FindStringOrdinal(FIND_FROMSTART, clip.c_str(), -1, L"https://", -1, TRUE) >= 0) {
          sel.range->Release();
          return;
        }
        auto from = clip.find_first_not_of(L" \t\n");
        auto to = clip.find_last_not_of(L" \t\n");
        std::wstring before = textBefore(sel.range, ec, (LONG)clip.size() * 2);
        std::wstring lf = newlinesAsLf(before);
        // HTML editors may substitute a nonbreaking space or discard trailing whitespace.
        std::replace(lf.begin(), lf.end(), L'\u00a0', L' ');
        std::replace(clip.begin(), clip.end(), L'\u00a0', L' ');
        auto pasted = clip.substr(0, clip.find_last_not_of(L" \t\n") + 1);
        lf.erase(lf.find_last_not_of(L" \t\n") + 1);
        if (lf.size() >= pasted.size() &&
            lf.compare(lf.size() - pasted.size(), pasted.size(), pasted) == 0) {
          track(ctx, sel.range);
          prior = before.size() > 512 ? before.substr(before.size() - 512) : before;
          question = clip.substr(from, to - from + 1);
          accepted.clear();
          mode = "answer";
          fileMode = true;
          limits = readLengthLimits();
          stream = predict(question, accepted, mode, limits, {}, "en", true);
          pasteDue = 0;
          release(pasteContext);
        }
      }
      sel.range->Release();
    });
  }
  void poll() {
    if (pasteDue) {
      if (GetTickCount64() >= pasteDue)
        startPasteQuestion();
      return;
    }
    if (!context || !anchor || !aiEnabled()) {
      clearPrediction();
      return;
    }
    ITfDocumentMgr *doc = nullptr;
    ITfContext *focused = nullptr;
    if (FAILED(manager->GetFocus(&doc)))
      return;
    if (doc) {
      HRESULT hr = doc->GetTop(&focused);
      doc->Release();
      if (FAILED(hr))
        return;
    }
    bool active = focused && focused == context;
    release(focused);
    if (!active) {
      clearAll();
      return;
    }
    ITfContext *ctx = context;
    timerRead(ctx, [this, ctx](TfEditCookie ec) {
      TF_SELECTION sel{};
      ULONG count = 0;
      if (FAILED(
              ctx->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &sel, &count)) ||
          !count) {
        return;
      }
      auto same = sameCaret(sel.range, ec);
      if (secure(ctx, sel.range, ec) || same == false) {
        sel.range->Release();
        clearAll();
        return;
      }
      if (!same.has_value()) {
        sel.range->Release();
        return;
      }
      verifyCommitUntil = 0;
      if (due && GetTickCount64() >= due) {
        due = 0;
        if (!fileMode && useCaretContext()) {
          auto prefix = textBeforeCaret(sel.range, ec);
          if (!prefix.empty()) question = std::move(prefix);
        }
        stream = predict(question, accepted, mode, limits, {}, fileMode ? "en" : "", fileMode);
      }
      if (stream) {
        bool completed, languageInterrupted;
        std::vector<std::wstring> next;
        {
          std::lock_guard<std::mutex> guard(stream->lock);
          if (!stream->rows.empty())
            next = stream->rows.front().words;
          if (!stream->mode.empty())
            mode = stream->mode;
          if (!stream->language.empty())
            replyLanguage = stream->language;
          completed = stream->done && next.empty();
          languageInterrupted = stream->languageInterrupted;
        }
        if (words != next || IsWindowVisible(popup) != BOOL(!next.empty())) {
          words = next;
          paint(sel.range, ec);
        }
        if (completed) {
          size_t used = characterCount(accepted);
          if (!fileMode && ((languageInterrupted && used > requestStart && used < limits.forMode(mode)) ||
              limits.needsMoreAnswer(mode, used, requestStart) ||
              needsMoreContinuation(mode, accepted, requestStart, limits))) {
            requestStart = used;
            stream = predict(question, accepted, mode, limits, lastAccepted, replyLanguage);
          } else {
            clearPrediction();
          }
        }
      }
      sel.range->Release();
    });
  }
  int symbol(WPARAM vk, LPARAM flags) {
    switch (vk) {
    case VK_BACK:
      return 0xff08;
    case VK_ESCAPE:
      return 0xff1b;
    case VK_SPACE:
      return 32;
    case VK_LEFT:
      return 0xff51;
    case VK_RIGHT:
      return 0xff53;
    case VK_UP:
      return 0xff52;
    case VK_DOWN:
      return 0xff54;
    case VK_PRIOR:
      return 0xff55;
    case VK_NEXT:
      return 0xff56;
    }
    BYTE keys[256];
    wchar_t text[8];
    if (!GetKeyboardState(keys) ||
        ToUnicodeEx((UINT)vk, (UINT)((flags >> 16) & 255), keys, text, 8, 4,
                    GetKeyboardLayout(0)) != 1)
      return 0;
    return text[0] < 128 ? (int)text[0] : 0;
  }
  bool wants(WPARAM vk, LPARAM flags) {
    if (restricted || !ime || GetKeyState(VK_CONTROL) < 0 ||
        GetKeyState(VK_MENU) < 0 || GetKeyState(VK_LWIN) < 0 ||
        GetKeyState(VK_RWIN) < 0)
      return false;
    if (!raw.empty())
      return vk == VK_RETURN || symbol(vk, flags) != 0;
    if (waitingForNext(vk))
      return true;
    if (!words.empty() && (vk == VK_TAB || vk == VK_ESCAPE ||
                           (vk >= '1' && vk < '1' + words.size())))
      return GetKeyState(VK_SHIFT) >= 0;
    if ((stream || due) && vk == VK_ESCAPE)
      return true;
    int ch = symbol(vk, flags);
    return (ch >= 'a' && ch <= 'z') ||
           (ch > 0 && ch < 128 && strchr(",.?!:;()[]/", ch));
  }
  bool waitingForNext(WPARAM vk) const {
    return stream && raw.empty() && words.empty() && !accepted.empty() &&
           GetKeyState(VK_SHIFT) >= 0 &&
           (vk == VK_TAB || (vk >= '1' && vk <= '3'));
  }
  bool key(ITfContext *ctx, ITfRange *&sel, TfEditCookie ec, WPARAM vk,
           LPARAM flags) {
    auto same = context == ctx && anchor ? sameCaret(sel, ec) : std::optional<bool>(false);
    if (same == false)
      clearAll();
    if (secure(ctx, sel, ec) || !wants(vk, flags)) {
      clearAll();
      return false;
    }
    if (raw.empty() && vk == VK_ESCAPE) {
      clearPrediction();
      return true;
    }
    if (waitingForNext(vk))
      return true;
    if (raw.empty() && !words.empty() &&
        (vk == VK_TAB || (vk >= '1' && vk < '1' + words.size()))) {
      if (!same.has_value())
        return true;
      size_t n = vk == VK_TAB ? 0 : vk - '1';
      std::wstring word = spaced(words[n], accepted.empty() ? question : accepted);
      if (fileMode && accepted.empty() && !prior.empty() && !iswspace(prior.back()) &&
          !word.empty() && !iswspace(word.front())) word.insert(0, 1, L' ');
      if (!insert(ctx, sel, ec, word)) {
        clearAll();
        return false;
      }
      accepted += word;
      lastAccepted = words[n];
      if (!fileMode && characterCount(accepted) >= limits.forMode(mode)) {
        clearPrediction();
        return true;
      }
      bool branch;
      {
        std::lock_guard<std::mutex> guard(stream->lock);
        branch = n != 0 || stream->rows.front().firstIsBranch;
      }
      if (branch) {
        stream->cancelled = true;
        requestStart = characterCount(accepted);
        stream = predict(question, accepted, mode, limits, lastAccepted, replyLanguage);
      } else {
        std::lock_guard<std::mutex> guard(stream->lock);
        stream->rows.pop_front();
      }
      // Switch rows in a fresh read session, once the host applies the write.
      // Keep the old row inert until poll replaces it or hides the window.
      words.clear();
      PostMessageW(popup, WM_APP + 2, 0, 0);
      return true;
    }
    clearPrediction();
    if (!anchor)
      track(ctx, sel);
    std::wstring commit;
    bool handled = true;
    int ch = symbol(vk, flags);
    // Judge the sentence from the document itself: letters typed with Shift or Caps
    // Lock reach the application directly and never enter `prior`.
    std::wstring typed = textBefore(sel, ec, 512);
    std::wstring sentence = currentSentence(typed.empty() ? prior : typed);
    if (vk == VK_RETURN && !raw.empty()) {
      const char *input = rime()->get_input(ime);
      commit = spaced(wide(input ? input : ""), prior);
      rime()->clear_composition(ime);
    } else if (raw.empty() && ch > 0 && ch < 128 && strchr(",.?!:;()[]/", ch) &&
               !sentence.empty() && !hasHan(sentence)) {
      // Inside an English sentence punctuation stays half-width ("?" not "？").
      commit = spaced(std::wstring(1, (wchar_t)ch), prior);
    } else {
      handled = rime()->process_key(ime, symbol(vk, flags), 0);
      RIME_STRUCT(RimeCommit, c);
      if (rime()->get_commit(ime, &c)) {
        if (c.text)
          commit = wide(c.text);
        rime()->free_commit(&c);
      }
    }
    if (!commit.empty() && !insert(ctx, sel, ec, commit)) {
      clearAll();
      return false;
    }
    raw.clear();
    words.clear();
    RIME_STRUCT(RimeContext, state);
    if (rime()->get_context(ime, &state)) {
      if (state.composition.preedit)
        raw = wide(state.composition.preedit);
      for (int i = 0; i < state.menu.num_candidates; i++)
        words.push_back(wide(state.menu.candidates[i].text));
      rime()->free_context(&state);
    }
    if (raw.empty() && !commit.empty() && aiEnabled()) {
      limits = readLengthLimits();
      auto now = typed.empty() ? prior : typed + commit;
      auto current = currentSentence(now);
      if (hasHan(current)) {
        question = prior;
      } else if (hasEnglishLetter(current) && endsWithQuestionMark(now)) {
        question = current + L"?";
        mode = "answer";
        fileMode = true;
      }
      if (!question.empty()) {
        due = GetTickCount64() + 600;
        SetTimer(popup, 1, 75, nullptr);
      }
    }
    schedulePaint();
    return handled;
  }

public:
  Service() { ++moduleUsers; }
  ~Service() {
    Deactivate();
    --moduleUsers;
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
    if (!out)
      return E_POINTER;
    *out = nullptr;
    if (iid == IID_IUnknown || iid == IID_ITfTextInputProcessor)
      *out = static_cast<ITfTextInputProcessor *>(this);
    else if (iid == IID_ITfKeyEventSink)
      *out = static_cast<ITfKeyEventSink *>(this);
    else if (iid == IID_ITfThreadMgrEventSink)
      *out = static_cast<ITfThreadMgrEventSink *>(this);
    else
      return E_NOINTERFACE;
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    auto n = --refs;
    if (!n)
      delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE Activate(ITfThreadMgr *mgr,
                                     TfClientId client) override {
    manager = mgr;
    manager->AddRef();
    id = client;
    ITfThreadMgrEx *ex = nullptr;
    if (SUCCEEDED(mgr->QueryInterface(IID_ITfThreadMgrEx, (void **)&ex))) {
      DWORD flags = 0;
      ex->GetActiveFlags(&flags);
      restricted = (flags & TF_TMF_SECUREMODE) != 0;
      ex->Release();
    }
    if (restricted)
      return S_OK;
    auto api = rime();
    if (!api || !(ime = api->create_session()) ||
        !api->select_schema(ime, "yuju_pinyin"))
      return E_FAIL;
    WNDCLASSW wc{};
    wc.hInstance = module;
    wc.lpfnWndProc = windowProc;
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.lpszClassName = L"YujuWordCandidates";
    RegisterClassW(&wc);
    popup = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
                            wc.lpszClassName, L"", WS_POPUP | WS_BORDER, 0, 0,
                            0, 0, nullptr, nullptr, module, this);
    if (!popup)
      return E_FAIL;
    ITfSource *src = nullptr;
    HRESULT hr = mgr->QueryInterface(IID_ITfSource, (void **)&src);
    if (SUCCEEDED(hr)) {
      hr = src->AdviseSink(IID_ITfThreadMgrEventSink,
                           static_cast<ITfThreadMgrEventSink *>(this), &cookie);
      src->Release();
    }
    if (FAILED(hr))
      return hr;
    ITfKeystrokeMgr *km = nullptr;
    hr = mgr->QueryInterface(IID_ITfKeystrokeMgr, (void **)&km);
    if (SUCCEEDED(hr)) {
      hr = km->AdviseKeyEventSink(id, this, TRUE);
      km->Release();
    }
    if (SUCCEEDED(hr) && !pasteWindow) {
      pasteHook = SetWindowsHookExW(WH_GETMESSAGE, onThreadMessage, nullptr, GetCurrentThreadId());
      if (pasteHook) pasteWindow = popup;
    }
    return hr;
  }
  HRESULT STDMETHODCALLTYPE Deactivate() override {
    if (!manager)
      return S_OK;
    if (pasteHook) {
      pasteWindow = nullptr;
      UnhookWindowsHookEx(pasteHook);
      pasteHook = nullptr;
    }
    clearAll();
    if (ime) {
      rime()->destroy_session(ime);
      ime = 0;
    }
    ITfKeystrokeMgr *km = nullptr;
    if (SUCCEEDED(manager->QueryInterface(IID_ITfKeystrokeMgr, (void **)&km))) {
      km->UnadviseKeyEventSink(id);
      km->Release();
    }
    ITfSource *src = nullptr;
    if (cookie != TF_INVALID_COOKIE &&
        SUCCEEDED(manager->QueryInterface(IID_ITfSource, (void **)&src))) {
      src->UnadviseSink(cookie);
      src->Release();
      cookie = TF_INVALID_COOKIE;
    }
    if (popup) {
      DestroyWindow(popup);
      popup = nullptr;
    }
    release(manager);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnTestKeyDown(ITfContext *ctx, WPARAM vk, LPARAM lp,
                                          BOOL *eaten) override {
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9)
      vk = '0' + vk - VK_NUMPAD0;
    *eaten = FALSE;
    if (selectionKey == vk && context == ctx && (lp & (1L << 30))) {
      *eaten = TRUE;
      return S_OK;
    }
    if (vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT || vk == VK_CAPITAL || vk == VK_CONTROL || vk == VK_MENU)
      return S_OK;
    if (!wants(vk, lp)) {
      if (pasteShortcut(vk)) notePaste(ctx);
      else clearAll();
      return S_OK;
    }
    edit(ctx, TF_ES_READ, [&](TfEditCookie ec) {
      TF_SELECTION sel{};
      ULONG n = 0;
      if (SUCCEEDED(ctx->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &sel, &n)) &&
          n) {
        if (context != ctx || (anchor && sameCaret(sel.range, ec) == false))
          clearAll();
        *eaten = !secure(ctx, sel.range, ec) && wants(vk, lp);
        sel.range->Release();
      }
    });
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnKeyDown(ITfContext *ctx, WPARAM vk, LPARAM lp,
                                      BOOL *eaten) override {
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9)
      vk = '0' + vk - VK_NUMPAD0;
    *eaten = FALSE;
    if (selectionKey == vk && context == ctx && (lp & (1L << 30))) {
      *eaten = TRUE;
      return S_OK;
    }
    selectionKey = 0;
    edit(ctx, TF_ES_READWRITE, [&](TfEditCookie ec) {
      TF_SELECTION sel{};
      ULONG n = 0;
      if (SUCCEEDED(ctx->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &sel, &n)) &&
          n) {
        bool selecting = !words.empty() &&
                         (vk == VK_TAB || vk == VK_SPACE ||
                          (vk >= '1' && vk <= '9'));
        *eaten = key(ctx, sel.range, ec, vk, lp);
        if (*eaten && selecting)
          selectionKey = vk;
        sel.range->Release();
      }
    });
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnTestKeyUp(ITfContext *, WPARAM vk, LPARAM,
                                        BOOL *e) override {
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9)
      vk = '0' + vk - VK_NUMPAD0;
    *e = vk == selectionKey;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnKeyUp(ITfContext *, WPARAM vk, LPARAM,
                                    BOOL *e) override {
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9)
      vk = '0' + vk - VK_NUMPAD0;
    *e = vk == selectionKey;
    if (*e)
      selectionKey = 0;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnPreservedKey(ITfContext *, REFGUID,
                                           BOOL *e) override {
    *e = FALSE;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnSetFocus(BOOL active) override {
    if (!active)
      clearAll();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnSetFocus(ITfDocumentMgr *focused,
                                       ITfDocumentMgr *previous) override {
    if (focused != previous)
      clearAll();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnInitDocumentMgr(ITfDocumentMgr *) override {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnUninitDocumentMgr(ITfDocumentMgr *) override {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnPushContext(ITfContext *pushed) override {
    ITfDocumentMgr *owner = nullptr;
    ITfDocumentMgr *other = nullptr;
    if (context && context != pushed && SUCCEEDED(context->GetDocumentMgr(&owner)) &&
        SUCCEEDED(pushed->GetDocumentMgr(&other)) && owner == other)
      clearAll();
    release(other);
    release(owner);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnPopContext(ITfContext *popped) override {
    if (popped == context)
      clearAll();
    return S_OK;
  }
};

class Factory final : public IClassFactory {
  ULONG refs = 1;

public:
  Factory() { ++moduleUsers; }
  ~Factory() { --moduleUsers; }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **p) override {
    *p = nullptr;
    if (iid != IID_IUnknown && iid != IID_IClassFactory)
      return E_NOINTERFACE;
    *p = this;
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    auto n = --refs;
    if (!n)
      delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown *outer, REFIID iid,
                                           void **p) override {
    if (outer)
      return CLASS_E_NOAGGREGATION;
    auto service = new Service;
    auto hr = service->QueryInterface(iid, p);
    service->Release();
    return hr;
  }
  HRESULT STDMETHODCALLTYPE LockServer(BOOL locked) override {
    if (locked)
      ++moduleUsers;
    else
      --moduleUsers;
    return S_OK;
  }
};

extern "C" __declspec(dllexport) HRESULT WINAPI DllGetClassObject(REFCLSID cls,
                                                                  REFIID iid,
                                                                  void **p) {
  if (cls != clsid)
    return CLASS_E_CLASSNOTAVAILABLE;
  auto f = new Factory;
  auto hr = f->QueryInterface(iid, p);
  f->Release();
  return hr;
}
extern "C" __declspec(dllexport) HRESULT WINAPI DllCanUnloadNow() {
  return moduleUsers.load() ? S_FALSE : S_OK;
}
extern "C" __declspec(dllexport) HRESULT WINAPI DllRegisterServer() {
  wchar_t path[MAX_PATH];
  GetModuleFileNameW(module, path, MAX_PATH);
  std::wstring key = std::wstring(comKey) + L"\\InprocServer32";
  auto put = [&](const wchar_t *name, const wchar_t *value) {
    return RegSetKeyValueW(HKEY_CLASSES_ROOT, key.c_str(), name, REG_SZ, value,
                           DWORD((wcslen(value) + 1) * sizeof(wchar_t)));
  };
  if (put(nullptr, path) != ERROR_SUCCESS ||
      put(L"ThreadingModel", L"Apartment") != ERROR_SUCCESS)
    return E_ACCESSDENIED;
  ITfInputProcessorProfiles *profiles = nullptr;
  HRESULT hr = CoCreateInstance(
      CLSID_TF_InputProcessorProfiles, nullptr, CLSCTX_INPROC_SERVER,
      IID_ITfInputProcessorProfiles, (void **)&profiles);
  if (FAILED(hr))
    return hr;
  hr = profiles->Register(clsid);
  const wchar_t *name = L"语句拼音";
  if (SUCCEEDED(hr))
    hr = profiles->AddLanguageProfile(clsid, 0x0804, profile, name,
                                      (ULONG)wcslen(name), path,
                                      (ULONG)wcslen(path), 0);
  if (SUCCEEDED(hr))
    hr = profiles->EnableLanguageProfile(clsid, 0x0804, profile, TRUE);
  profiles->Release();
  if (FAILED(hr))
    return hr;
  ITfCategoryMgr *category = nullptr;
  hr = CoCreateInstance(CLSID_TF_CategoryMgr, nullptr, CLSCTX_INPROC_SERVER,
                        IID_ITfCategoryMgr, (void **)&category);
  if (SUCCEEDED(hr)) {
    hr = category->RegisterCategory(clsid, GUID_TFCAT_TIP_KEYBOARD, clsid);
    category->Release();
  }
  return hr;
}
extern "C" __declspec(dllexport) HRESULT WINAPI DllUnregisterServer() {
  ITfInputProcessorProfiles *profiles = nullptr;
  if (SUCCEEDED(CoCreateInstance(
          CLSID_TF_InputProcessorProfiles, nullptr, CLSCTX_INPROC_SERVER,
          IID_ITfInputProcessorProfiles, (void **)&profiles))) {
    profiles->Unregister(clsid);
    profiles->Release();
  }
  ITfCategoryMgr *category = nullptr;
  if (SUCCEEDED(CoCreateInstance(CLSID_TF_CategoryMgr, nullptr,
                                 CLSCTX_INPROC_SERVER, IID_ITfCategoryMgr,
                                 (void **)&category))) {
    category->UnregisterCategory(clsid, GUID_TFCAT_TIP_KEYBOARD, clsid);
    category->Release();
  }
  auto r = RegDeleteTreeW(HKEY_CLASSES_ROOT, comKey);
  return r == ERROR_FILE_NOT_FOUND ? S_OK : HRESULT_FROM_WIN32(r);
}
BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH)
    module = h;
  return TRUE;
}
