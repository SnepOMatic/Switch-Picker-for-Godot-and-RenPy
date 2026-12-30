#!/usr/bin/env python3
"""MCP server: build, deploy to and drive a Nintendo Switch for the Godot ports.

Runs on the Windows PC (it needs WSL for builds and LAN access to the console).

On the Switch:
  - an FTP sysmodule such as sys-ftpd (TCP 5000): file access while games run.
  - hbmenu's netloader (port 28280) for launch(): hbmenu open with Y pressed
    (press it with the separate `switch` MCP's controller, or by hand).
  Button presses and screen capture are not part of this server (sys-botbase
  support was removed: it is not running on the console); use the `switch` MCP.

Config: environment variables (set them in the MCP server entry):
  SWITCH_IP (192.168.0.29)   SWITCH_FTP_PORT (5000)
  SWITCH_FTP_USER (anonymous)   SWITCH_FTP_PASS ("")
  PICKER_DIR (the folder above this file's folder)   WSL_DISTRO (default distro)
  NXLINK (/opt/devkitpro/tools/bin/nxlink, run inside WSL)

Install:  pip install "mcp[cli]"
Run:      python server.py        (stdio transport)
"""
import datetime
import fnmatch
import ftplib
import io
import os
import socket
import subprocess
import threading
import time
from pathlib import Path

from mcp.server.fastmcp import FastMCP

SWITCH_IP = os.environ.get("SWITCH_IP", "192.168.0.29")
FTP_PORT = int(os.environ.get("SWITCH_FTP_PORT", "5000"))
FTP_USER = os.environ.get("SWITCH_FTP_USER", "anonymous")
FTP_PASS = os.environ.get("SWITCH_FTP_PASS", "")
PICKER_DIR = Path(os.environ.get("PICKER_DIR", Path(__file__).resolve().parent.parent))
WSL_DISTRO = os.environ.get("WSL_DISTRO", "")
NXLINK = os.environ.get("NXLINK", "/opt/devkitpro/tools/bin/nxlink")
LOG_ROOT = PICKER_DIR / "switch_logs"

ENGINE_NRO = {
    "godot4": "godot4_loader.nro",
    "godot4mono": "godot4_mono_loader.nro",
    "godot3": "godot3_loader.nro",
    "renpy": "renpy_loader.nro",
}

# Dependency builds build_start() can run besides the engines (commands run from
# the engine-picker folder in WSL).
DEP_STEPS = {
    # The SDL3 Switch fork, installed into devkitPro portlibs. Same configure/build/
    # install as the fork's build-switch.sh (run here directly because a Windows
    # checkout of that script has CRLF line endings, which bash rejects). Its own
    # build-switch/ belongs to the Windows (MSYS2) devkitPro, so WSL builds in
    # build-switch-wsl/ and installs into WSL's portlibs.
    "sdl3": (
        "cd ../SDL3 && T=$DEVKITPRO/cmake/Switch.cmake && P=$DEVKITPRO/portlibs/switch && "
        "G=$(command -v ninja >/dev/null 2>&1 && echo '-G Ninja') && "
        "cmake -S . -B build-switch-wsl $G -DCMAKE_TOOLCHAIN_FILE=$T -DCMAKE_BUILD_TYPE=Release "
        "-DCMAKE_INSTALL_PREFIX=$P -DCMAKE_DISABLE_PRECOMPILE_HEADERS:BOOL=ON -DSDL_STATIC=ON "
        "-DSDL_DUMMYVIDEO=OFF -DSDL_SHARED=OFF -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF -DSDL_ARMSVE2=OFF && "
        "cmake --build build-switch-wsl --parallel $JOBS && "
        "{ if [ -w $P ]; then cmake --install build-switch-wsl; "
        "else echo 'portlibs not writable: needs: sudo cmake --install build-switch-wsl (in SDL3)'; exit 1; fi; }"
    ),
    # SDL3_image for the Ren'Py 8.6 loader, into RenpySwitch/deps/sdl3_image.
    "sdl3image": "cd ../renpy_switch/RenpySwitch && bash build_sdl3_image_switch.sh",
    # One-time Ren'Py 8.6.2 prerequisites from setup.bash: Cython >= 3.3 for python3.13
    # (8.6's minimum), and the matching SDK (it compiles the .rpyc files). An older SDK
    # in renpy_sdk/ is moved aside to renpy_sdk-<old version>, not deleted.
    "renpyprep": (
        "cd ../renpy_switch/RenpySwitch && "
        "python3.13 -m pip install --user --break-system-packages 'Cython>=3.3.0' && "
        "if [ ! -d renpy_sdk/renpy-8.6.2-sdk ]; then "
        "  for d in renpy_sdk/renpy-*-sdk; do [ -d \"$d\" ] && mv renpy_sdk \"renpy_sdk-$(basename $d)\" && break; done; "
        "  curl -fLO https://www.renpy.org/dl/8.6.2/renpy-8.6.2-sdk.tar.bz2 && mkdir -p renpy_sdk && "
        "  tar -xjf renpy-8.6.2-sdk.tar.bz2 -C renpy_sdk && mv renpy-8.6.2-sdk.tar.bz2 renpy_sdk/; "
        "fi && ls renpy_sdk"
    ),
    # Full engine build (Cython generate, static modules, CMake from scratch, romfs,
    # lib.zip) then the loader NRO. Needed once after an engine version change; the
    # 'renpy' engine row is the quick incremental rebuild after that.
    "renpyfull": "cd ../renpy_switch/RenpySwitch && SKIP_GAME=1 bash build.bash && bash build_loader.sh",
    # Godot 3 C#: headless Linux editor with mono, the generated C# bindings, GodotSharp.dll.
    "godot3glue": "cd ../godot3-switch && bash modules/mono/generate_glue_switch.sh",
}

mcp = FastMCP("switch-dev")
_build = {"proc": None, "log": None, "started": 0.0, "what": ""}


# ---------------------------------------------------------------- helpers

def _wsl_path(p: Path) -> str:
    s = str(p).replace("\\", "/")
    if len(s) > 1 and s[1] == ":":
        return "/mnt/" + s[0].lower() + s[2:]
    return s


def _wsl(cmd: str, **kw) -> subprocess.Popen:
    args = ["wsl.exe"]
    if WSL_DISTRO:
        args += ["-d", WSL_DISTRO]
    args += ["-e", "bash", "-lc", cmd]   # -e: no default-shell pass (it expanded $PATH early)
    return subprocess.Popen(args, **kw)


def _ftp() -> ftplib.FTP:
    f = ftplib.FTP()
    f.connect(SWITCH_IP, FTP_PORT, timeout=15)
    f.login(FTP_USER, FTP_PASS)
    return f


def _ftp_list(f: ftplib.FTP, d: str) -> list[str]:
    try:
        return sorted(os.path.basename(n) for n in f.nlst(d) if os.path.basename(n) not in (".", ".."))
    except ftplib.all_errors:
        return []


def _ftp_mkdirs(f: ftplib.FTP, d: str) -> None:
    cur = ""
    for part in [p for p in d.split("/") if p]:
        cur += "/" + part
        try:
            f.mkd(cur)
        except ftplib.all_errors:
            pass


def _ftp_rmtree(f: ftplib.FTP, d: str) -> int:
    n = 0
    for name in _ftp_list(f, d):
        p = f"{d}/{name}"
        try:
            f.delete(p)
            n += 1
        except ftplib.all_errors:
            n += _ftp_rmtree(f, p)
    try:
        f.rmd(d)
    except ftplib.all_errors:
        pass
    return n


def _remote(d: str, name: str = "") -> str:
    """Absolute SD-card path for FTP commands; d may be "" (the SD root)."""
    d = d.strip("/")
    p = "/" + d if d else ""
    return f"{p}/{name}" if name else (p or "/")


def _netloader_ready(timeout: float = 1.0) -> bool:
    """hbmenu's netloader answers nxlink's UDP discovery ping ("nxboot" sent to
    port 28280) with "bootnx" to the client port 28771. Best effort: a firewall
    may drop the reply. Never probe it over TCP: hbmenu takes any TCP connection
    on 28280 as the transfer and shows "Error getting name length"."""
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            s.bind(("", 28771))
            s.settimeout(timeout)
            s.sendto(b"nxboot", (SWITCH_IP, 28280))
            data, _ = s.recvfrom(64)
            return data.startswith(b"bootnx")
    except OSError:
        return False


def _tail(path: Path, lines: int) -> str:
    try:
        data = path.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return ""
    return "\n".join(data[-lines:])


# ------------------------------------------------------------------ tools

@mcp.tool()
def switch_status() -> str:
    """Check what is reachable on the Switch: FTP and hbmenu's netloader."""
    out = [f"switch {SWITCH_IP}"]
    try:
        f = _ftp()
        out.append(f"ftp: ok, /godot has {len(_ftp_list(f, '/godot'))} entries")
        f.quit()
    except ftplib.all_errors as e:
        out.append(f"ftp: NOT reachable on port {FTP_PORT} ({e})")
    if _netloader_ready(2.0):
        out.append("netloader: listening (hbmenu is waiting for nxlink)")
    else:
        out.append("netloader: no reply to the discovery ping (not waiting, or the reply was blocked)")
    return "\n".join(out)


@mcp.tool()
def build_start(engines: str = "godot4", jobs: int = 10, lto: str = "no", deko3d_debug: bool = False) -> str:
    """Start build_engines.sh in WSL in the background (space-separated engines:
    godot4 godot4mono godot3 renpy, 'baker' for the PC shader baker that
    prebuild_shaders.sh uses, and/or 'picker' for game_picker.nro via make,
    using its own build_wsl/ object dir; dependencies: 'sdl3' (the SDL3 Switch
    fork into portlibs), 'sdl3image' (SDL3_image for the Ren'Py 8.6 loader);
    'renpyprep' (Cython 3.3 + the Ren'Py 8.6.2 SDK), 'renpyfull' (full Ren'Py engine build
    + loader), 'godot3glue' (Godot 3 C# bindings + GodotSharp.dll); these run first, in the order given). Poll with build_status()."""
    if _build["proc"] and _build["proc"].poll() is None:
        return f"a build is already running ({_build['what']}); see build_status()"
    names = engines.split()
    want_picker = "picker" in names
    deps = [e for e in names if e in DEP_STEPS]
    names = [e for e in names if e != "picker" and e not in DEP_STEPS]
    for e in names:
        if e not in ENGINE_NRO and e != "baker":
            return f"unknown engine '{e}' (use: {' '.join(ENGINE_NRO)} baker picker {' '.join(DEP_STEPS)})"
    LOG_ROOT.mkdir(parents=True, exist_ok=True)
    log = LOG_ROOT / "build.log"
    env = f"JOBS={int(jobs)} LTO={lto}" + (" DEKO3D_DEBUG=yes" if deko3d_debug else "")
    steps = [f"cd '{_wsl_path(PICKER_DIR)}'"]
    for d in deps:
        steps.append(f"( export DEVKITPRO=${{DEVKITPRO:-/opt/devkitpro}} JOBS={int(jobs)} && {DEP_STEPS[d]} )")
    if want_picker:
        steps.append("export DEVKITPRO=${DEVKITPRO:-/opt/devkitpro} && export PATH=$DEVKITPRO/devkitA64/bin:$DEVKITPRO/tools/bin:$PATH"
                     " && mkdir -p romfs/Contents && cp -f splash.png romfs/Contents/"
                     f" && make -j{int(jobs)} BUILD=build_wsl")
    if names:
        steps.append(f"{env} ./build_engines.sh {' '.join(names)}")
    cmd = " && ".join(steps)
    fh = open(log, "wb")
    _build.update(proc=_wsl(cmd, stdout=fh, stderr=subprocess.STDOUT), log=log, started=time.time(), what=engines)
    return f"started: {cmd}\nlog: {log}"


@mcp.tool()
def prebuild_shaders(game: str, play: bool = False, no_game: bool = False, keep: bool = False) -> str:
    """Run prebuild_shaders.sh in WSL in the background: bake a Godot 4 game's
    shaders for the Switch on this PC (needs './build_engines.sh baker' first).
    game: path of a .pck/.apk/.zip/.exe on this PC (Windows or WSL form). The zip
    lands in engine-picker/prebuilt_shaders/. Shares the build slot: poll with
    build_status(). play opens the game in a window to play (capture mode)."""
    if _build["proc"] and _build["proc"].poll() is None:
        return f"a build is already running ({_build['what']}); see build_status()"
    LOG_ROOT.mkdir(parents=True, exist_ok=True)
    log = LOG_ROOT / "build.log"
    opts = (" --play" if play else "") + (" --no-game" if no_game else "") + (" --keep" if keep else "")
    q = game.replace("'", "'\\''")
    cmd = f"cd '{_wsl_path(PICKER_DIR)}' && bash ./prebuild_shaders.sh{opts} '{q}'"
    fh = open(log, "wb")
    _build.update(proc=_wsl(cmd, stdout=fh, stderr=subprocess.STDOUT), log=log, started=time.time(), what=f"prebuild {game}")
    return f"started: {cmd}\nlog: {log}"


@mcp.tool()
def build_status(tail: int = 30) -> str:
    """State of the background build, the error lines found so far, and the log tail."""
    p = _build["proc"]
    if not p:
        return "no build started in this session"
    rc = p.poll()
    state = "RUNNING" if rc is None else ("OK" if rc == 0 else f"FAILED (exit {rc})")
    text = _tail(_build["log"], 100000)
    errors = [l for l in text.splitlines() if " error" in l or "Error " in l or "BUILD FAILED" in l or l.startswith("XX ")]
    out = [f"{state} after {int(time.time() - _build['started'])} s ({_build['what']})"]
    if errors:
        out.append("errors:\n" + "\n".join(errors[-25:]))
    out.append("tail:\n" + _tail(_build["log"], tail))
    return "\n".join(out)


_upload = {"state": "idle", "result": "", "started": 0.0}


def _log(msg: str) -> None:
    try:
        with open(LOG_ROOT / "mcp_server.log", "a", encoding="utf-8") as lf:
            lf.write(f"{datetime.datetime.now():%Y-%m-%d %H:%M:%S} {msg}\n")
    except OSError:
        pass


def _upload_worker(jobs):
    out = []
    try:
        f = _ftp()
        for local, rdir in jobs:
            if not local.exists():
                out.append(f"missing: {local}")
                continue
            _ftp_mkdirs(f, rdir)
            remote = f"{rdir}/{local.name}"
            t0 = time.time()
            with open(local, "rb") as fh:
                f.storbinary(f"STOR {remote}.part", fh, blocksize=1 << 20)
            try:
                f.delete(remote)
            except ftplib.all_errors:
                pass
            f.rename(remote + ".part", remote)
            mtime = datetime.datetime.fromtimestamp(local.stat().st_mtime).strftime("%Y-%m-%d %H:%M:%S")
            out.append(f"{local.name}: {local.stat().st_size / 1e6:.1f} MB (built {mtime}) -> {remote} in {time.time() - t0:.0f} s")
        f.quit()
        _upload["state"] = "done"
    except Exception as e:  # noqa: BLE001 - reported to the caller
        out.append(f"FAILED: {e}")
        _upload["state"] = "failed"
    _upload["result"] = "\n".join(out)
    _log(f"upload {_upload['state']}: {_upload['result']}")


@mcp.tool()
def upload(engines: str = "godot4", picker: bool = False, picker_dir: str = "/switch", wait: int = 45) -> str:
    """FTP dist/engines/<engine>_loader.nro to sdmc:/switch/engines/ (and optionally
    game_picker.nro). Uploads as .part and renames when complete. Runs in the
    background (an 80 MB engine takes about a minute over Wi-Fi, longer than a tool
    call may last): waits up to `wait` seconds, then returns; poll upload_status()."""
    if _upload["state"] == "running":
        return "an upload is already running; poll upload_status()"
    jobs = []
    for e in engines.split():
        if e not in ENGINE_NRO:
            return f"unknown engine '{e}'"
        jobs.append((PICKER_DIR / "dist" / "engines" / ENGINE_NRO[e], "/switch/engines"))
    if picker:
        jobs.append((PICKER_DIR / "game_picker.nro", picker_dir))
    _upload.update(state="running", result="", started=time.time())
    t = threading.Thread(target=_upload_worker, args=(jobs,), daemon=True)
    t.start()
    t.join(max(0, min(wait, 50)))
    return upload_status()


@mcp.tool()
def upload_status() -> str:
    """State of the last upload(): running (with elapsed seconds), done or failed."""
    if _upload["state"] == "running":
        return f"running for {time.time() - _upload['started']:.0f} s"
    return f"{_upload['state']}\n{_upload['result']}"


def _merge_settings(text: str, changes: dict[str, str]) -> str:
    """The .settings text with these keys changed (an empty value: the line goes). Every
    other line stays as it is."""
    left = dict(changes)
    out = []
    for line in text.splitlines():
        key = line.split("#", 1)[0].split("=", 1)[0].strip().lower()
        if key in changes:
            if left.get(key):
                out.append(f"{key} = {left[key]}")
            left.pop(key, None)
            continue
        out.append(line)
    out += [f"{k} = {v}" for k, v in left.items() if v]
    return "\n".join(out) + "\n"


@mcp.tool()
def set_game_settings(game_file: str, extra: str | None = None, shaders: str = "", render_scale: int = 0,
                      clocks: str = "", renderer: str = "", reset: bool = False) -> str:
    """Change <game_file>.settings on the SD card; what isn't given stays as it is.
    game_file: a file in sdmc:/godot ('disc_golf_city.pck'), or with its folder
    ('godot_alt/Some Game.pck'). extra: engine arguments the picker appends, "" removes
    them (one with a space in it: "--switch-setting=a/b=C D", quotes included); shaders:
    lazy/upfront; render_scale: Godot 4 3D render scale in percent (100/90/75/66/50);
    clocks: normal/boost; renderer: default/vulkan/deko3d/opengl. reset: delete the file.
    Only used when the game is started from the picker; launch() takes extra_args itself."""
    game_file = game_file.replace("\\", "/").removeprefix("sdmc:").strip("/")
    if ".." in game_file.split("/"):
        return "no '..' in game_file: give the folder, e.g. godot_alt/Game.pck"
    if extra is not None and ("\n" in extra or "#" in extra or len(extra) > 240):
        return "extra: one line, without '#', of at most 240 characters"
    if "/" not in game_file:
        game_file = "godot/" + game_file
    folder, name = os.path.split(game_file)
    f = _ftp()
    try:
        if name not in _ftp_list(f, _remote(folder)):
            return f"no such game: /{game_file}"
        remote = f"/{game_file}.settings"
        if reset:
            try:
                f.delete(remote)
            except ftplib.all_errors:
                pass
            return f"removed {remote}"
        old = io.BytesIO()
        if name + ".settings" in _ftp_list(f, _remote(folder)):
            f.retrbinary(f"RETR {remote}", old.write)  # An error here must not lose the file.
        changes = {k: v for k, v in (("shaders", shaders), ("clocks", clocks), ("renderer", renderer)) if v}
        if render_scale:
            changes["render_scale"] = str(render_scale)
        if extra is not None:
            changes["extra"] = extra
        text = _merge_settings(old.getvalue().decode("utf-8", "replace"), changes)
        f.storbinary(f"STOR {remote}", io.BytesIO(text.encode()))
        return f"wrote {remote}:\n{text}"
    finally:
        f.close()


@mcp.tool()
def fetch(patterns: list[str]) -> str:
    """Download files from the SD card into switch_logs/<timestamp>/ (same folder
    structure). Patterns are SD-card paths with wildcards in the file name;
    'path|N' keeps only the newest N matches (name order). Examples:
    'godot/logs/godot4_*.txt|1', 'godot/dump/*', 'atmosphere/crash_reports/*.log|1'."""
    stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    out_dir = LOG_ROOT / stamp
    out_dir.mkdir(parents=True, exist_ok=True)
    f = _ftp()
    got, missing = [], []
    for spec in patterns:
        limit = 0
        if "|" in spec:
            spec, n = spec.rsplit("|", 1)
            limit = int(n)
        spec = spec.strip().lstrip("/").replace("\\", "/")
        d, pat = os.path.split(spec)
        names = [n for n in _ftp_list(f, _remote(d)) if fnmatch.fnmatch(n, pat)]
        if limit:
            names = names[-limit:]
        if not names:
            missing.append(spec)
        for n in names:
            local = out_dir / d / n
            local.parent.mkdir(parents=True, exist_ok=True)
            try:
                with open(local, "wb") as fh:
                    f.retrbinary(f"RETR {_remote(d, n)}", fh.write, blocksize=1 << 20)
                got.append(f"{d}/{n} ({local.stat().st_size} bytes)")
            except ftplib.all_errors as e:
                missing.append(f"{d}/{n}: {e}")
    f.quit()
    manifest = [f"fetched {stamp}", f"files ({len(got)}):"] + ["  " + g for g in got] + [f"missing ({len(missing)}):"] + ["  " + m for m in missing]
    (out_dir / "MANIFEST.txt").write_text("\n".join(manifest), encoding="utf-8")
    (LOG_ROOT / "LATEST.txt").write_text(str(out_dir), encoding="utf-8")
    return f"local folder: {out_dir}\n" + "\n".join(manifest)


@mcp.tool()
def read_remote_text(path: str, tail: int = 80, grep: str = "") -> str:
    """Read a text file straight from the SD card (e.g. 'godot/logs/godot4_....txt',
    or 'godot/logs/godot4_*.txt' for the newest match). Returns the last `tail`
    lines, or only lines containing `grep`."""
    f = _ftp()
    path = path.lstrip("/")
    d, pat = os.path.split(path)
    names = [n for n in _ftp_list(f, _remote(d)) if fnmatch.fnmatch(n, pat)]
    if not names:
        f.quit()
        return f"no match for {path}"
    buf = io.BytesIO()
    f.retrbinary(f"RETR {_remote(d, names[-1])}", buf.write)
    f.quit()
    lines = buf.getvalue().decode("utf-8", "replace").splitlines()
    if grep:
        lines = [l for l in lines if grep in l]
    return f"== {_remote(d, names[-1])} ({len(lines)} lines{' matching' if grep else ''})\n" + "\n".join(l[:400] for l in lines[-tail:])


@mcp.tool()
def delete_remote(path: str) -> str:
    """Delete a file or a whole folder on the SD card. Restricted to /godot/dump,
    /godot/glsl, /godot/deko3d_errors.txt and /switch/godot4/diag_* (diagnosis data)."""
    p = "/" + path.strip("/")
    allowed = p in ("/godot/dump", "/godot/glsl", "/godot/deko3d_errors.txt") or p.startswith("/switch/godot4/diag_")
    if not allowed or ".." in p:
        return f"refused: {p} is not diagnosis data"
    f = _ftp()
    try:
        f.delete(p)
        msg = f"deleted file {p}"
    except ftplib.all_errors:
        msg = f"deleted folder {p} ({_ftp_rmtree(f, p)} files)"
    f.quit()
    return msg


@mcp.tool()
def close_game() -> str:
    """Ask the running game to quit: creates sdmc:/switch/exit_request, which the
    Godot 4, Godot 3 and Ren'Py runtimes check about once a second. They remove it
    and shut down as for HOME -> Close (Ren'Py only once its script has loaded),
    ending at the HOME menu (possibly with a "software was closed" notice: press A)."""
    f = _ftp()
    try:
        f.storbinary("STOR /switch/exit_request", io.BytesIO(b"exit\n"))
    finally:
        f.quit()
    return "wrote /switch/exit_request; the game should quit within a few seconds"


@mcp.tool()
def launch(game_file: str, engine: str = "godot4", extra_args: str = "", renderer: str = "deko3d") -> str:
    """Start a game without the picker: nxlink sends dist/engines/<engine> to
    hbmenu's netloader. hbmenu must already be in netloader mode (Y pressed).
    Godot engines get the picker's arguments (--main-pack "sdmc:/godot/<game_file>"
    and the renderer) plus extra_args. For engine 'renpy' only extra_args are
    passed (e.g. --archive "sdmc:/renpy/X.zip" --kind zip --root "X/game/") and
    game_file is ignored."""
    if engine not in ENGINE_NRO:
        return f"unknown engine '{engine}'"
    nro = PICKER_DIR / "dist" / "engines" / ENGINE_NRO[engine]
    if not nro.exists():
        return f"missing: {nro}"
    render = ("--rendering-driver deko3d --rendering-method mobile" if renderer == "deko3d"
              else "--rendering-driver opengl3 --rendering-method gl_compatibility")
    # nxlink parses options itself: everything for the NRO goes in one --args string.
    if engine == "renpy":
        nro_args = extra_args.strip()
    else:
        nro_args = f'--main-pack "sdmc:/godot/{game_file}" {render} {extra_args}'.strip()
    cmd = f"{NXLINK} -a {SWITCH_IP} --args '{nro_args}' '{_wsl_path(nro)}'"
    # No pre-check (see _netloader_ready): if Y was pressed a moment ago the
    # netloader may not be up yet, so retry a refused connection a few times.
    for attempt in range(4):
        p = _wsl(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        try:
            out, _ = p.communicate(timeout=180)
        except subprocess.TimeoutExpired:
            p.kill()
            return "nxlink timed out after 180 s (is hbmenu in netloader mode?)"
        text = out.decode("utf-8", "replace")
        if p.returncode == 0 or "Connection to" not in text or attempt == 3:
            break
        time.sleep(2)
    return f"{cmd}\nexit {p.returncode} (attempt {attempt + 1})\n{text[-1500:]}"


if __name__ == "__main__":
    import sys
    import traceback

    # Startup problems are hard to see from the desktop app: keep a small log.
    try:
        LOG_ROOT.mkdir(parents=True, exist_ok=True)
        with open(LOG_ROOT / "mcp_server.log", "a", encoding="utf-8") as _lf:
            _lf.write(f"{datetime.datetime.now():%Y-%m-%d %H:%M:%S} start: {sys.executable} (Python {sys.version.split()[0]})\n")
    except OSError:
        pass
    try:
        mcp.run()
    except BaseException:
        try:
            with open(LOG_ROOT / "mcp_server.log", "a", encoding="utf-8") as _lf:
                _lf.write(traceback.format_exc() + "\n")
        except OSError:
            pass
        traceback.print_exc(file=sys.stderr)
        raise
