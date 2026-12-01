"""Run with the packaged interpreter after building and running make_reference_fixtures.py.

--live additionally analyzes two public sample documents using the configured DeepSeek key.
All clipboard operations occur on a new, private Windows window station.
"""
import argparse
import ctypes as ct
from ctypes import wintypes as wt
import importlib.util
import json
from pathlib import Path
import sys
import tempfile
import threading
import time
from unittest.mock import patch

root = Path(__file__).resolve().parents[1]
runtime = root / ".build/windows/out/Documents"
spec = importlib.util.spec_from_file_location("documents", runtime / "document_worker.py")
worker = importlib.util.module_from_spec(spec)
spec.loader.exec_module(worker)


def copy_on_private_station(text, user, kernel, html=None):
    # A clipboard owner window is required to publish an HGLOBAL.
    user.CreateWindowExW.restype = wt.HWND
    owner = user.CreateWindowExW(0, "STATIC", "", 0, 0, 0, 0, 0, None, None, None, None)
    assert owner
    assert user.OpenClipboard(wt.HWND(owner))
    try:
        assert user.EmptyClipboard()
        formats = [(13, ct.create_unicode_buffer(text))]
        if html:
            formats.append((user.RegisterClipboardFormatW("HTML Format"), ct.create_string_buffer(html)))
        for fmt, buf in formats:
            kernel.GlobalAlloc.restype = wt.HGLOBAL
            data = wt.HGLOBAL(kernel.GlobalAlloc(2, ct.sizeof(buf)))
            kernel.GlobalLock.restype = ct.c_void_p
            dest = kernel.GlobalLock(data)
            assert dest
            ct.memmove(dest, buf, ct.sizeof(buf))
            kernel.GlobalUnlock(data)
            user.SetClipboardData.restype = wt.HANDLE
            assert user.SetClipboardData(fmt, data)
    finally:
        user.CloseClipboard()
        user.DestroyWindow(wt.HWND(owner))


def clipboard_test(live):
    user, kernel = ct.windll.user32, ct.windll.kernel32
    user.CreateWindowStationW.restype = wt.HANDLE
    station = user.CreateWindowStationW(None, 0, 0xF037F, None)
    assert station and user.SetProcessWindowStation(wt.HANDLE(station)), "private clipboard unavailable"
    user.CreateDesktopW.restype = wt.HANDLE
    desktop = user.CreateDesktopW("YujuTest", None, None, 0, 0x1FF, None)
    assert desktop and user.SetThreadDesktop(wt.HANDLE(desktop))
    event = threading.Event()
    running = threading.Event()
    running.set()

    def active(_):
        event.set()
        return int(running.is_set())

    with patch.object(worker, "preference", active), patch.object(worker, "owns_startup", return_value=True), \
         patch.object(sys, "executable", str(runtime / "pythonw.exe")):
        def watch_private():
            assert user.SetThreadDesktop(wt.HANDLE(desktop))
            worker.watch()
        thread = threading.Thread(target=watch_private, daemon=True)
        thread.start()
        try:
            assert event.wait(4)
            time.sleep(.35)
            copy_on_private_station("ordinary text", user, kernel)
            time.sleep(.6)
            target = worker.STATE / "links.json"
            assert not target.exists()
            urls = ("https://example.com https://www.w3.org/WAI/ER/tests/xhtml/testfiles/resources/pdf/dummy.pdf"
                    if live else "http://127.0.0.1/")
            html = "<html><!--StartFragment-->" + "".join(
                '<a href="' + u + '"><b>课程资料</b></a>' for u in urls.split()) + "<!--EndFragment--></html>"
            copy_on_private_station("课程资料", user, kernel, html.encode())
            until = time.monotonic() + (160 if live else 12)
            while thread.is_alive() and time.monotonic() < until:
                if target.exists():
                    data = json.loads(target.read_text(encoding="utf-8"))
                    if data.get("analysis") or data.get("errors"): break
                time.sleep(.2)
            result = json.loads(target.read_text(encoding="utf-8"))
            if live:
                assert not result["errors"], result["errors"]
                assert "Dummy PDF file" in result["knowledge"] and "Example Domain" in result["knowledge"]
                assert result["analysis"] and len(result["sources"]) == 2
                assert all("课程资料" in s for s in result["sources"])
            else:
                assert result["errors"] and not result["knowledge"]
        finally:
            running.clear()
            thread.join(4)
    print("Copy without paste, background worker and result persistence OK")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--live", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        worker.STATE = Path(tmp)
        folder = root / ".build/windows/reference-fixtures"
        worker.index([str(folder)])
        db = json.loads((worker.STATE / "course_index.json").read_text(encoding="utf-8"))
        for ext in ("pdf", "html", "docx", "xlsx", "pptx", "rtf", "txt", "md", "csv"):
            assert any(piece.startswith("sample." + ext + " |") and "Cobalt317" in piece
                       for piece in db["knowledge"].split("[File: "))
        print("Nine course document formats OK")
        assert worker.links("见（https://example.com/x），https://example.com/x。") == ["https://example.com/x"]
        snippet = ('SourceURL:https://example.com/dir/page\r\n<body><a href="/outside">outside</a>'
                   '<a href="read?x=1&amp;y=2"><!--StartFragment--><b>阅读</b>资料<!--EndFragment--></a></body>').encode()
        target = worker.clipboard_targets("阅读资料", snippet, b"", "")
        assert target == [{"url":"https://example.com/dir/read?x=1&y=2", "title":"阅读资料"}]
        assert worker.clipboard_targets("", b"", br'{\field{\*\fldinst HYPERLINK "https://example.com/a"}}', "")[0]["url"] == "https://example.com/a"
        assert not any(worker.public_address(ip) for ip in ("127.0.0.1", "::1", "10.0.0.1", "169.254.1.1"))
        clipboard_test(args.live)
