"""Build the Windows x64 TSF component, settings app and NSIS installer."""
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import urllib.request
import zipfile

ROOT = Path(__file__).resolve().parent.parent
WORK = ROOT / ".build/windows"
PAYLOAD = WORK / "out"
SHA = "f850177bb2d256574348258f221730dbf3d358a53dbeca4bd49cdc338d927438"
URL = "https://github.com/rime/librime/releases/download/1.17.0/rime-33e7814-Windows-clang-x64.7z"


def run(command, **kwargs):
    subprocess.run([str(arg) for arg in command], check=True, cwd=ROOT, **kwargs)


def executable(name, env, candidates):
    for tool in [os.getenv(env), shutil.which(name), *candidates]:
        if tool and Path(tool).is_file():
            return Path(tool).resolve()
    raise SystemExit(f"Missing {name}. Set {env} to its full path.")


def document_runtime():
    packages = [
        ("https://www.python.org/ftp/python/3.14.10/python-3.14.10-embed-amd64.zip",
         "90905e64a840557d8c1bc4f5b74db3d7ee85e3ffb217611cac1c7813acea4159"),
        ("https://files.pythonhosted.org/packages/9d/b5/36b52010264f40f35fcd469f62586c0d88753c16682f2e156c42347f884b/pypdf-7.2.0-py3-none-any.whl",
         "5edb9b033dd55cecead9303370e6854c1a3b979669bde1c46024cde0228405b1"),
    ]
    dest = PAYLOAD / "Documents"
    dest.mkdir(exist_ok=True)
    for url, digest in packages:
        archive = WORK / url.rsplit("/", 1)[1]
        if not archive.exists():
            with urllib.request.urlopen(url, timeout=120) as response:
                data = response.read()
            if hashlib.sha256(data).hexdigest() != digest:
                raise RuntimeError(f"Download checksum mismatch: {archive.name}")
            archive.write_bytes(data)
        if hashlib.sha256(archive.read_bytes()).hexdigest() != digest:
            raise RuntimeError(f"Checksum mismatch: {archive.name}")
        if archive.suffix == ".zip":
            with zipfile.ZipFile(archive) as z:
                z.extractall(dest)
        else:
            shutil.copy2(archive, dest / "pypdf.whl")
    (dest / "python314._pth").write_text("python314.zip\n.\npypdf.whl\n", encoding="ascii")
    shutil.copy2(ROOT / "Scripts/document_worker.py", dest)


def main():
    PAYLOAD.mkdir(parents=True, exist_ok=True)
    document_runtime()
    (ROOT / "dist").mkdir(exist_ok=True)
    zig = executable("zig", "ZIG", [WORK / "tools/ziglang/zig"])
    if subprocess.check_output([zig, "version"], text=True).strip() != "0.13.0":
        raise SystemExit("Use Zig 0.13.0 for this build.")
    nsis = executable("makensis", "MAKENSIS", [
        Path(os.getenv("ProgramFiles(x86)", ".")) / "NSIS/makensis.exe",
        WORK / "makensis/3.13/bin/makensis",
    ])
    archive = WORK / "rime.7z"
    if not archive.exists():
        with urllib.request.urlopen(URL, timeout=90) as response:
            data = response.read()
        if hashlib.sha256(data).hexdigest() != SHA:
            raise SystemExit("Windows librime download failed checksum verification.")
        archive.write_bytes(data)
    if hashlib.sha256(archive.read_bytes()).hexdigest() != SHA:
        raise SystemExit(f"Unexpected librime checksum: {archive}")
    dep = WORK / "rime"
    dep.mkdir(exist_ok=True)
    run(["tar", "-xf", archive, "-C", dep])
    sdk = dep / "dist"
    flags = [zig, "c++", "-target", "x86_64-windows-gnu", "-std=c++17", "-Os"]
    if os.name == "nt":  # the text helpers the IME relies on; stop before packaging if they break
        run([*flags, "Windows/common_test.cpp", "-o", WORK / "common_test.exe", "-luser32", "-ladvapi32"])
        run([WORK / "common_test.exe"])
    run([*flags, "-I" + str(sdk / "include"), "-shared", "Windows/ime.cpp",
         "-o", PAYLOAD / "YujuIME.dll", "-lmsctf", "-lole32", "-loleaut32", "-luuid",
         "-luser32", "-lgdi32", "-lshell32", "-ladvapi32", "-lwinhttp"])
    run([*flags, "-municode", "-Wl,--subsystem,windows", "Windows/settings.cpp",
         "-o", PAYLOAD / "YujuSettings.exe", "-luser32", "-lgdi32", "-ladvapi32",
         "-lcomdlg32", "-lshell32", "-lole32", "-lshlwapi", "-lxmllite", "-luuid"])
    shutil.copy2(sdk / "lib/rime.dll", PAYLOAD / "rime.dll")
    compiled = PAYLOAD / "Rime/build"
    compiled.mkdir(parents=True, exist_ok=True)
    if os.name == "nt":
        user = WORK / "rime-user"
        user.mkdir(exist_ok=True)
        env = dict(os.environ, PATH=str(sdk / "lib") + os.pathsep + os.environ["PATH"])
        run([sdk / "bin/rime_deployer.exe", "--build", user, ROOT / "Resources/Rime", compiled], env=env)
    elif sys.platform == "darwin":
        data = ROOT / "dist/Yuju.app/Contents/Resources/Rime/build"
        if not data.is_dir():
            run(["bash", "Scripts/build.sh"])
        shutil.copytree(data, compiled, dirs_exist_ok=True)
    else:
        raise SystemExit("Build on macOS or Windows.")
    # Each TSF host owns a Rime engine. Use the bundled dictionaries without opening
    # a shared writable LevelDB from several applications at once.
    schema = compiled / "yuju_pinyin.schema.yaml"
    setting = "  enable_user_dict: false\n"
    schema_text = schema.read_text(encoding="utf-8").replace(setting, "")
    schema.write_text(schema_text.replace("\ntranslator:\n", "\ntranslator:\n" + setting, 1), encoding="utf-8")
    assert (compiled / "yuju.table.bin").stat().st_size > 100000
    env = os.environ.copy()
    if (nsis.parent.parent / "share/nsis").is_dir():
        env["NSISDIR"] = str(nsis.parent.parent / "share/nsis")
    switch = "/" if os.name == "nt" else "-"
    run([nsis, switch + "INPUTCHARSET", "UTF8", switch + "V2",
         switch + "DPAYLOAD=" + str(PAYLOAD), "Windows/setup.nsi"], env=env)
    print(ROOT / "dist/Yuju-Setup-Windows-x64.exe")


if __name__ == "__main__":
    main()
