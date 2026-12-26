"""Builds the plugin and the mod zip (works with Fluffy, Vortex and by hand). Needs Python and Zig: pip install ziglang
usage: python build.py [--tests]"""
import os, subprocess, sys, zipfile

VERSION = "0.3.1"
ROOT = os.path.dirname(os.path.abspath(__file__))
os.chdir(ROOT)
os.makedirs("build", exist_ok=True); os.makedirs("dist", exist_ok=True)

def cc(*args):
    subprocess.run([sys.executable, "-m", "ziglang", "cc", "-target", "x86_64-windows-gnu", "-O2", "-s", *args], check=True)

cc("-Wall", "-Wextra", "-shared", "-o", "build/SkillVideoDeviceCache.dll", "src/SkillVideoDeviceCache.c",
   "-ldxgi", "-lmfplat", "-lmfuuid", "-lole32", "-luuid")
if "--tests" in sys.argv:
    cc("-municode", "-o", "build/svdctest.exe", "tests/svdctest.c", "-ld3d11", "-ld3d12", "-ldxgi", "-lmfplat", "-lmf",
       "-lmfreadwrite", "-lmfuuid", "-lole32", "-luuid", "-lpsapi")

P = "reframework/plugins/"
common = [("build/SkillVideoDeviceCache.dll", P + "SkillVideoDeviceCache.dll"),
          ("src/SkillVideoDeviceCache.ini", P + "SkillVideoDeviceCache.ini"),
          ("package/SkillVideoDeviceCache-README.txt", P + "SkillVideoDeviceCache-README.txt")]
for kind, files in (("Fluffy", [("package/modinfo.ini", "modinfo.ini")] + common),):
    out = f"dist/SkillVideoDeviceCache-{VERSION}-{kind}.zip"
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
        for src, name in files:
            data = open(src, "rb").read()
            if not src.endswith(".dll"): data = data.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n")
            z.writestr(name, data)
    print("wrote", out)
