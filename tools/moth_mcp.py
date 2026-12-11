#!/usr/bin/env python3
"""Repo-local MCP server for Moth (Polyend Play composer firmware).

Runs over stdio (newline-delimited JSON-RPC 2.0) using Python 3 stdlib only,
so contributors can connect any MCP client via `.mcp.json` with zero setup.
"""
from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
SERVER_NAME = "moth"
SERVER_VERSION = "0.1.0"
SUPPORTED_PROTOCOL = "2024-11-05"
SAFE_NAME_RE = re.compile(r"^[A-Za-z0-9._-]+$")
MAX_OUTPUT_CHARS = 24000


def _clamp(text: str, limit: int = MAX_OUTPUT_CHARS) -> str:
    if len(text) <= limit:
        return text
    head = limit // 3
    tail = limit - head - 80
    return (
        text[:head]
        + f"\n\n... [truncated {len(text) - head - tail} chars] ...\n\n"
        + text[-tail:]
    )


def _run(
    cmd: list[str],
    cwd: Path = ROOT,
    timeout: int = 300,
) -> tuple[int, str]:
    proc = subprocess.run(
        cmd,
        cwd=str(cwd),
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        timeout=timeout,
    )
    return proc.returncode, _clamp(proc.stdout)


def _validate_token(value: str, label: str) -> str:
    if not value or not SAFE_NAME_RE.match(value):
        raise ValueError(f"invalid {label}: {value!r} (allowed: [A-Za-z0-9._-]+)")
    return value


def _tool_overview(_args: dict[str, Any]) -> str:
    return (
        f"Moth repository root: {ROOT}\n\n"
        "Architecture:\n"
        "  engine/          Voice pool, tracks, and synth engines (plain C11, no sdk/ includes)\n"
        "  fx/              Insert and master effects (plain C11, no sdk/ includes)\n"
        "  seq/             Step sequencer, 17 generators, scales, MOD matrix (plain C11)\n"
        "  model/           Project, patterns, session, automation, samples (plain C11)\n"
        "  rt/              Real-time command queue, resolution, telemetry (plain C11)\n"
        "  ui/              Display lists, Big Type renderer, fonts, theme\n"
        "  apps/composer/   Play application & board glue (only layer touching sdk/)\n"
        "  tests/           Host unit/audio/UI tests and golden WAVs\n"
        "  tools/           Release gates, check_ramfunc.py, check_abi.py, profilers, twin walks\n"
        "  sdk/             moth-sdk submodule (libplay HAL, PC simulator, flash tools)\n\n"
        "Hard real-time & board rules:\n"
        "  - .ramfunc calls: BL/BLX in .ramfunc may only target .ramfunc/.ramfunc_hi (no flash calls);\n"
        "    no VDIV/VSQRT inside *_render symbols (enforced by tools/check_ramfunc.py).\n"
        "  - No libm.a members and no newlib printf in the board image (enforced by tools/gates.sh).\n"
        "  - Strict C11 DSP flags: -Wall -Wextra -Werror -Wdouble-promotion -fsingle-precision-constant.\n"
        "  - Board profiling: build with moth_build(mode='profile'), flash, then query WK/STATS via\n"
        "    moth_board_profile while playing a song on the Play.\n"
    )


def _tool_memory_map(_args: dict[str, Any]) -> str:
    ld_path = ROOT / "sdk" / "libplay" / "boards" / "k66" / "moth_app.ld"
    if not ld_path.is_file():
        raise FileNotFoundError(f"missing linker script: {ld_path}")
    lines = ["Linker MEMORY regions (sdk/libplay/boards/k66/moth_app.ld):"]
    in_mem = False
    for raw in ld_path.read_text().splitlines():
        s = raw.strip()
        if s.startswith("MEMORY"):
            in_mem = True
            continue
        if in_mem:
            if s.startswith("}"):
                break
            if s and not s.startswith("/*") and not s.startswith("*"):
                lines.append("  " + s)

    map_path = ROOT / "apps" / "composer" / "build" / "composer.map"
    if map_path.is_file():
        lines.append("\nBuilt ELF section sizes (apps/composer/build/composer.map):")
        sec_re = re.compile(
            r"^(\.(?:text|data|bss|ramfunc|ramfunc_hi|sdram_bss|sample_bss|project_bss|session_bss))\s+(0x[0-9a-fA-F]+)\s+(0x[0-9a-fA-F]+)"
        )
        for raw in map_path.read_text(errors="replace").splitlines():
            m = sec_re.match(raw)
            if m:
                size = int(m.group(3), 16)
                lines.append(f"  {m.group(1):14s} origin={m.group(2)} size={m.group(3)} ({size:,} B)")
    else:
        lines.append("\nNo built composer.map found yet; run moth_gates or moth_build to inspect exact usage.")
    return "\n".join(lines)


def _tool_search_params(args: dict[str, Any]) -> str:
    query = str(args.get("query", "")).strip()
    if not query:
        raise ValueError("query is required")
    limit = int(args.get("limit", 30))
    limit = max(1, min(limit, 100))

    search_dirs = [
        "engine",
        "fx",
        "model",
        "apps/composer/pages",
        "apps/composer/control",
    ]
    cmd = ["grep", "-rn", "-i", "-F", "--include=*.c", "--include=*.h", query, *search_dirs]
    proc = subprocess.run(cmd, cwd=str(ROOT), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if proc.returncode not in (0, 1):
        raise RuntimeError(proc.stderr.strip() or "grep failed")
    matches = [line for line in proc.stdout.splitlines() if line.strip()]
    if not matches:
        return f"No matches for {query!r} in {', '.join(search_dirs)}."
    shown = matches[:limit]
    extra = f"\n... ({len(matches) - limit} more matches)" if len(matches) > limit else ""
    return f"Found {len(matches)} match(es) for {query!r}:\n" + "\n".join(shown) + extra


def _tool_test(args: dict[str, Any]) -> str:
    target = str(args.get("target", "")).strip()
    if target:
        _validate_token(target, "target")
        rc, out = _run(["make", "-j4", target], timeout=300)
        if rc == 0 and (ROOT / "build" / target).is_file():
            rc2, run_out = _run([str(ROOT / "build" / target)], timeout=120)
            out = f"{out}\n--- ./build/{target} ---\n{run_out}"
            rc = rc2
    else:
        rc, out = _run(["make", "-j4", "test"], timeout=600)
    if rc != 0:
        raise RuntimeError(f"test failed (exit {rc}):\n{out}")
    return out


def _tool_gates(args: dict[str, Any]) -> str:
    tag = _validate_token(str(args.get("tag", "gate")).strip() or "gate", "tag")
    rc, out = _run(["bash", "tools/gates.sh", tag], timeout=300)
    if rc != 0:
        raise RuntimeError(f"gates failed (exit {rc}):\n{out}")
    return out


def _tool_build(args: dict[str, Any]) -> str:
    mode = str(args.get("mode", "release")).strip()
    image_name = _validate_token(str(args.get("image_name", "moth")).strip() or "moth", "image_name")
    composer_dir = ROOT / "apps" / "composer"

    if mode == "sim":
        rc, out = _run(["make", "-j4", "sim"], timeout=300)
        if rc != 0:
            raise RuntimeError(f"sim build failed (exit {rc}):\n{out}")
        return out + f"\nSimulator binary: {composer_dir / 'build' / 'sim' / 'composer'}"

    mode_defines = {
        "release": None,
        "profile": "-DSOAK=1 -DENGINE_PROFILE=1",
        "diag": "-DP2_DIAG=1",
    }
    if mode not in mode_defines:
        raise ValueError(f"unknown build mode {mode!r}; expected one of: release, profile, diag, sim")

    rc_clean, out_clean = _run(["make", "-C", str(composer_dir), "clean"], timeout=60)
    if rc_clean != 0:
        raise RuntimeError(f"clean failed (exit {rc_clean}):\n{out_clean}")

    cmd = ["make", "-C", str(composer_dir), "-j4", "PLAY=1", f"IMAGE_NAME={image_name}"]
    if mode_defines[mode]:
        cmd.append(f"P2_DEFINES={mode_defines[mode]}")
    cmd.append("image")

    rc, out = _run(cmd, timeout=300)
    if rc != 0:
        raise RuntimeError(f"{mode} build failed (exit {rc}):\n{out}")
    ppf = composer_dir / "build" / f"{image_name}_p0_0xb1000.ppf"
    return out + f"\nImage ({mode}): {ppf}"


def _tool_sim_check(args: dict[str, Any]) -> str:
    suite = str(args.get("suite", "walk")).strip()
    cmds = {
        "walk": ["make", "walk"],
        "asan": ["bash", "tools/asan-boot.sh"],
        "fuzz": ["make", "fuzz-ui", "FUZZ_SEEDS=1-4", "FUZZ_JOBS=4"],
    }
    if suite not in cmds:
        raise ValueError(f"unknown suite {suite!r}; expected one of: {', '.join(cmds)}")
    rc, out = _run(cmds[suite], timeout=300)
    if rc != 0:
        raise RuntimeError(f"sim check {suite!r} failed (exit {rc}):\n{out}")
    return out


def _tool_profile(args: dict[str, Any]) -> str:
    kind = str(args.get("kind", "loopstat")).strip()
    if kind == "loopstat":
        rc, out = _run(["make", "loopstat"], timeout=180)
    elif kind == "loopstat_fx":
        rc, out = _run(["make", "build/fx_bench.o"], timeout=180)
        if rc == 0:
            objdump = subprocess.check_output(
                ["make", "-s", "-C", str(ROOT / "apps" / "composer"), "print-cross"],
                text=True,
            ).strip() + "objdump"
            rc, out2 = _run(["python3", "tools/loopstat_fx.py", "build/fx_bench.o", objdump], timeout=60)
            out = f"{out}\n{out2}"
    elif kind == "m4prof":
        elf = ROOT / "apps" / "composer" / "build" / "composer.elf"
        if not elf.is_file():
            raise FileNotFoundError(f"missing {elf}; run moth_build or moth_gates first")
        rc, out = _run(["python3", "tools/m4prof.py", str(elf), "--top", "25"], timeout=60)
    elif kind in ("fxprof", "modprof"):
        rc, out = _run(["make", kind], timeout=180)
    else:
        raise ValueError(f"unknown profile kind {kind!r}; expected: loopstat, loopstat_fx, m4prof, fxprof, modprof")

    if rc != 0:
        raise RuntimeError(f"profile {kind!r} failed (exit {rc}):\n{out}")
    return out


def _tool_board_profile(args: dict[str, Any]) -> str:
    action = str(args.get("action", "stats")).strip()
    if action not in ("stats", "wk", "reset_max"):
        raise ValueError(f"unknown action {action!r}; expected: stats, wk, reset_max")

    flashenv_py = ROOT / "build" / "flashenv" / "bin" / "python"
    py_exe = str(flashenv_py) if flashenv_py.is_file() else sys.executable

    snippet = (
        "import sys; sys.path.insert(0, 'tools'); "
        "from board_link import Board; "
        "b = Board(); "
        "b.pump(0.2); "
        f"act = {action!r}; "
        "cmd = 'MX' if act == 'reset_max' else 'STATS'; "
        "b.text(cmd); "
        "b.pump(1.2); "
        "lines = [f'{k}: {t}' for _, k, t in b.lines[-20:]]; "
        "print('\\n'.join(lines) if lines else 'no syslog lines received'); "
        "print('stat:', b.stat); "
        "print('soak:', b.soak)"
    )
    rc, out = _run([py_exe, "-c", snippet], timeout=20)
    if rc != 0:
        raise RuntimeError(
            "board profile failed (is a Play running the moth_build(mode='profile') image connected via USB?):\n"
            + out
        )
    return out


def _flashenv_python() -> Path:
    return ROOT / "build" / "flashenv" / "bin" / "python"


def _check_header(rel: str) -> bool:
    for base in (Path("/usr/include"), Path("/usr/local/include"), Path("/usr/include/x86_64-linux-gnu")):
        if (base / rel).is_file():
            return True
    return False


def _tool_doctor(_args: dict[str, Any]) -> str:
    lines: list[str] = [f"Moth environment check ({ROOT}):", ""]

    sdk_ok = (ROOT / "sdk" / "libplay" / "app.mk").is_file()
    lines.append(f"[{'OK' if sdk_ok else 'MISSING'}] sdk/ submodule (sdk/libplay/app.mk)")

    for tool in ("cc", "gcc", "make", "python3", "mkfs.fat"):
        found = shutil.which(tool)
        lines.append(f"[{'OK' if found else 'MISSING'}] {tool}: {found or 'not on PATH'}")

    cfg_path = ROOT / "config.mk"
    lines.append(f"[{'OK' if cfg_path.is_file() else 'INFO'}] config.mk: {'present' if cfg_path.is_file() else 'missing (using PATH defaults; run moth_setup)'}")

    cross = ""
    try:
        cross = subprocess.check_output(
            ["make", "-s", "-C", str(ROOT / "apps" / "composer"), "print-cross"],
            text=True,
            timeout=10,
        ).strip()
    except Exception:
        cross = "arm-none-eabi-"
    arm_gcc = cross + "gcc"
    arm_bin = shutil.which(arm_gcc) or (arm_gcc if Path(arm_gcc).is_file() else None)
    if arm_bin:
        rc, ver = _run([arm_bin, "--version"], timeout=10)
        first = ver.splitlines()[0] if ver else "ok"
        lines.append(f"[{'OK' if rc == 0 else 'WARN'}] ARM toolchain ({arm_gcc}): {first}")
    else:
        lines.append(f"[MISSING] ARM toolchain ({arm_gcc}): not found")

    for hdr in ("X11/Xlib.h", "alsa/asoundlib.h"):
        lines.append(f"[{'OK' if _check_header(hdr) else 'MISSING'}] simulator header: {hdr}")

    fpy = _flashenv_python()
    if fpy.is_file():
        rc, _ = _run([str(fpy), "-c", "import usb.core"], timeout=10)
        lines.append(f"[{'OK' if rc == 0 else 'WARN'}] flashenv ({fpy}): {'pyusb ready' if rc == 0 else 'missing pyusb (run moth_setup)'}")
    else:
        lines.append(f"[MISSING] flashenv ({fpy}): run moth_setup(action='flashenv')")

    renode = shutil.which("renode")
    eve_root = os.environ.get("EVE_EMU_ROOT", "")
    if cfg_path.is_file() and not eve_root:
        for raw in cfg_path.read_text(errors="replace").splitlines():
            s = raw.strip()
            if s.startswith("EVE_EMU_ROOT"):
                eve_root = s.split("=", 1)[-1].strip()
    lines.append(f"[{'OK' if renode else 'OPT'}] renode (optional, for make asm-test): {renode or 'not on PATH'}")
    lines.append(f"[{'OK' if eve_root and Path(eve_root).exists() else 'OPT'}] EVE_EMU_ROOT (optional): {eve_root or 'unset (using built-in rasterizer)'}")
    lines.append(f"[{'OK' if _check_header('valgrind/callgrind.h') else 'OPT'}] valgrind/callgrind.h (optional, for make fxprof)")

    udev = Path("/etc/udev/rules.d/70-play.rules")
    if udev.is_file():
        lines.append(f"[OK] udev rule: {udev}")
    else:
        lines.append(
            "[WARN] udev rule missing at /etc/udev/rules.d/70-play.rules "
            "(for non-root USB flashing/profiling run: "
            "sudo cp sdk/tools/70-play.rules /etc/udev/rules.d/ && sudo udevadm control --reload-rules)"
        )
    return "\n".join(lines)


def _setup_submodules() -> str:
    rc, out = _run(["git", "submodule", "update", "--init", "--recursive"], timeout=300)
    if rc != 0:
        raise RuntimeError(f"submodule update failed (exit {rc}):\n{out}")
    return f"submodules: ok\n{out}".strip()


def _setup_config_mk() -> str:
    dst = ROOT / "config.mk"
    src = ROOT / "config.mk.example"
    if dst.is_file():
        return "config.mk: already exists (left unchanged)"
    if not src.is_file():
        raise FileNotFoundError(f"missing template: {src}")
    shutil.copy2(src, dst)
    return "config.mk: copied from config.mk.example"


def _setup_flashenv() -> str:
    venv_dir = ROOT / "build" / "flashenv"
    fpy = _flashenv_python()
    logs: list[str] = []
    if not fpy.is_file():
        venv_dir.parent.mkdir(parents=True, exist_ok=True)
        rc, out = _run([sys.executable, "-m", "venv", str(venv_dir)], timeout=120)
        if rc != 0:
            raise RuntimeError(f"venv creation failed (exit {rc}):\n{out}")
        logs.append(f"created venv at {venv_dir}")
    pip = venv_dir / "bin" / "pip"
    rc, out = _run([str(pip), "install", "pyusb"], timeout=180)
    if rc != 0:
        raise RuntimeError(f"pyusb install failed (exit {rc}):\n{out}")
    logs.append(out.strip())
    return "\n".join(logs)


def _tool_setup(args: dict[str, Any]) -> str:
    action = str(args.get("action", "all")).strip()
    actions = {
        "submodules": _setup_submodules,
        "config_mk": _setup_config_mk,
        "flashenv": _setup_flashenv,
    }
    if action == "all":
        parts = [_setup_submodules(), _setup_config_mk(), _setup_flashenv(), _tool_doctor({})]
        return "\n\n".join(parts)
    if action not in actions:
        raise ValueError(f"unknown setup action {action!r}; expected: all, submodules, flashenv, config_mk")
    return actions[action]()


def _resolve_in_root(raw: str, label: str, must_exist: bool = False) -> Path:
    cleaned = raw.strip()
    if not cleaned:
        raise ValueError(f"{label} path is required")
    p = Path(cleaned)
    resolved = (p if p.is_absolute() else (ROOT / p)).resolve()
    try:
        resolved.relative_to(ROOT.resolve())
    except ValueError as exc:
        raise ValueError(f"{label} path must stay inside {ROOT}: {raw!r}") from exc
    if must_exist and not resolved.is_file():
        raise FileNotFoundError(f"{label} not found: {resolved}")
    return resolved


def _resolve_ppf(image: str) -> Path:
    resolved = _resolve_in_root(image, "image", must_exist=True)
    if resolved.suffix != ".ppf":
        raise ValueError(f"image must be a .ppf file: {resolved}")
    return resolved


def _tool_flash(args: dict[str, Any]) -> str:
    mode = str(args.get("mode", "dry_run")).strip()
    if mode not in ("dry_run", "flash", "verify"):
        raise ValueError(f"unknown flash mode {mode!r}; expected: dry_run, flash, verify")

    ppf = _resolve_ppf(str(args.get("image", "")))
    fpy = _flashenv_python()
    py_exe = str(fpy) if fpy.is_file() else sys.executable
    flasher = ROOT / "sdk" / "tools" / "play_flash.py"

    mode_flags = {
        "dry_run": ["--dry-run"],
        "flash": ["--no-verify", "--results", "none"],
        "verify": ["--verify-only", "--results", "none"],
    }
    rc, out = _run([py_exe, str(flasher), str(ppf), *mode_flags[mode]], timeout=180)
    if rc != 0:
        raise RuntimeError(f"play_flash ({mode}) failed (exit {rc}):\n{out}")
    if mode == "flash":
        out += "\n\nNext: power-cycle the Play, wait for USB re-enumeration, and run moth_flash(..., mode='verify')."
    return out


def _tool_board_screenshot(args: dict[str, Any]) -> str:
    label = _validate_token(str(args.get("label", "screen")).strip() or "screen", "label")
    fpy = _flashenv_python()
    py_exe = str(fpy) if fpy.is_file() else sys.executable
    shot_tool = ROOT / "sdk" / "tools" / "play_screenshot.py"
    out_dir = ROOT / "build" / "screenshots"
    rc, out = _run(
        [py_exe, str(shot_tool), "--out", str(out_dir), "--label", label],
        timeout=30,
    )
    if rc != 0:
        raise RuntimeError(f"play_screenshot failed (exit {rc}):\n{out}")
    return out


def _tool_sim_run(args: dict[str, Any]) -> str:
    script_arg = str(args.get("script", "")).strip()
    script_lines = args.get("script_lines")
    if not script_arg and (not isinstance(script_lines, str) or not script_lines.strip()):
        raise ValueError("provide either 'script' (path) or non-empty 'script_lines'")

    if script_arg:
        script_path = _resolve_in_root(script_arg, "script", must_exist=True)
    else:
        script_path = ROOT / "build" / "mcp_sim" / "script.txt"
        script_path.parent.mkdir(parents=True, exist_ok=True)
        text = script_lines if script_lines.endswith("\n") else script_lines + "\n"
        script_path.write_text(text)

    shots_raw = str(args.get("shots_dir", "build/mcp_sim/shots")).strip() or "build/mcp_sim/shots"
    shots_dir = _resolve_in_root(shots_raw, "shots_dir")
    shots_dir.mkdir(parents=True, exist_ok=True)

    timeout = int(args.get("timeout", 30))
    timeout = max(1, min(timeout, 180))

    sim_bin = ROOT / "apps" / "composer" / "build" / "sim" / "composer"
    if not sim_bin.is_file():
        rc_b, out_b = _run(["make", "-j4", "sim"], timeout=300)
        if rc_b != 0 or not sim_bin.is_file():
            raise RuntimeError(f"sim build failed (exit {rc_b}):\n{out_b}")

    cmd = [
        str(sim_bin),
        "--headless",
        "--script",
        str(script_path),
        "--shots",
        str(shots_dir),
    ]
    wav_path: Path | None = None
    if str(args.get("wav", "")).strip():
        wav_path = _resolve_in_root(str(args["wav"]), "wav")
        wav_path.parent.mkdir(parents=True, exist_ok=True)
        cmd.extend(["--wav", str(wav_path)])
    if str(args.get("sd", "")).strip():
        sd_path = _resolve_in_root(str(args["sd"]), "sd", must_exist=True)
        cmd.extend(["--sd", str(sd_path)])
    if str(args.get("skin", "")).strip():
        skin_path = _resolve_in_root(str(args["skin"]), "skin", must_exist=True)
        cmd.extend(["--skin", str(skin_path)])

    rc, out = _run(cmd, timeout=timeout)
    if rc != 0:
        raise RuntimeError(f"sim run failed (exit {rc}):\n{out}")

    shots = sorted(str(p.relative_to(ROOT)) for p in shots_dir.iterdir() if p.is_file())
    parts = [out.strip() or "(no simulator stdout)"]
    parts.append(f"Shots ({len(shots)} in {shots_dir.relative_to(ROOT)}): " + (", ".join(shots) if shots else "none"))
    if wav_path is not None:
        parts.append(f"WAV: {wav_path.relative_to(ROOT)} ({'written' if wav_path.is_file() else 'missing'})")
    return "\n".join(parts)


TOOLS: list[dict[str, Any]] = [
    {
        "name": "moth_overview",
        "description": "Return Moth repository architecture, layer boundaries, .ramfunc rules, and board constraints.",
        "inputSchema": {"type": "object", "properties": {}, "additionalProperties": False},
        "handler": _tool_overview,
    },
    {
        "name": "moth_memory_map",
        "description": "Show Flash, SRAM, .ramfunc, and SDRAM memory map from the SDK K66 linker script and composer.map (if built).",
        "inputSchema": {"type": "object", "properties": {}, "additionalProperties": False},
        "handler": _tool_memory_map,
    },
    {
        "name": "moth_search_params",
        "description": "Search synth, FX, sequencer, and UI parameter definitions across engine/, fx/, model/, and apps/composer/.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "query": {"type": "string", "description": "Case-insensitive substring to search for."},
                "limit": {"type": "integer", "description": "Maximum matches to return (1-100, default 30)."},
            },
            "required": ["query"],
        },
        "handler": _tool_search_params,
    },
    {
        "name": "moth_test",
        "description": "Run the full host test suite (`make -j4 test`) or build & run a single test target.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "target": {"type": "string", "description": "Optional Makefile test binary name (e.g. test_engine). Omit for full suite."},
            },
        },
        "handler": _tool_test,
    },
    {
        "name": "moth_gates",
        "description": "Run tools/gates.sh (flash/SRAM headroom, ABI stamp, header deps, and libm/printf symbol audit).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "tag": {"type": "string", "description": "Snapshot tag passed to tools/gates.sh (default: gate)."},
            },
        },
        "handler": _tool_gates,
    },
    {
        "name": "moth_build",
        "description": "Build a clean firmware image (release, profile with -DSOAK=1 -DENGINE_PROFILE=1, diag with -DP2_DIAG=1) or the PC twin simulator (sim).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "mode": {
                    "type": "string",
                    "enum": ["release", "profile", "diag", "sim"],
                    "description": "Build mode: release (normal board .ppf), profile (SOAK + ENGINE_PROFILE), diag (P2_DIAG), or sim (PC twin).",
                },
                "image_name": {"type": "string", "description": "IMAGE_NAME prefix for board .ppf builds (default: moth)."},
            },
            "required": ["mode"],
        },
        "handler": _tool_build,
    },
    {
        "name": "moth_sim_check",
        "description": "Run a PC twin simulator check: walk (make walk), asan (tools/asan-boot.sh), or fuzz (4 ASan seeds).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "suite": {
                    "type": "string",
                    "enum": ["walk", "asan", "fuzz"],
                    "description": "Simulator suite to run (default: walk).",
                },
            },
        },
        "handler": _tool_sim_check,
    },
    {
        "name": "moth_profile",
        "description": "Run offline/host profilers: loopstat, loopstat_fx, m4prof (on built composer.elf), fxprof, or modprof.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "kind": {
                    "type": "string",
                    "enum": ["loopstat", "loopstat_fx", "m4prof", "fxprof", "modprof"],
                    "description": "Profiler to run (default: loopstat).",
                },
            },
        },
        "handler": _tool_profile,
    },
    {
        "name": "moth_board_profile",
        "description": "Query live WK/STATS counters or reset peaks (MX) over USB from a Play running the profile build (SOAK + ENGINE_PROFILE).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "action": {
                    "type": "string",
                    "enum": ["stats", "wk", "reset_max"],
                    "description": "Action: stats (STATS), wk (capture WK/STAT syslog), or reset_max (MX).",
                },
            },
        },
        "handler": _tool_board_profile,
    },
    {
        "name": "moth_doctor",
        "description": "Check repo setup: sdk/ submodule, host/ARM toolchains, simulator headers, build/flashenv, optional tools, and udev rules.",
        "inputSchema": {"type": "object", "properties": {}, "additionalProperties": False},
        "handler": _tool_doctor,
    },
    {
        "name": "moth_setup",
        "description": "Bootstrap repo dependencies: init submodules, copy config.mk.example (without overwriting config.mk), and install build/flashenv (pyusb).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "action": {
                    "type": "string",
                    "enum": ["all", "submodules", "flashenv", "config_mk"],
                    "description": "Setup step to run (default: all).",
                },
            },
        },
        "handler": _tool_setup,
    },
    {
        "name": "moth_flash",
        "description": "Validate or flash a *_p0_0xb1000.ppf firmware image using sdk/tools/play_flash.py (dry_run, flash, or verify).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "image": {"type": "string", "description": "Path to .ppf image (relative to repo root or inside it)."},
                "mode": {
                    "type": "string",
                    "enum": ["dry_run", "flash", "verify"],
                    "description": "dry_run (validate contract only), flash (write 0x0..0xB1000), or verify (read-back SHA-256 after power-cycle).",
                },
            },
            "required": ["image"],
        },
        "handler": _tool_flash,
    },
    {
        "name": "moth_board_screenshot",
        "description": "Capture a live upright 320x240 PNG screenshot over USB from a connected Play into build/screenshots/.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "label": {"type": "string", "description": "Filename label prefix (default: screen)."},
            },
        },
        "handler": _tool_board_screenshot,
    },
    {
        "name": "moth_sim_run",
        "description": "Run Moth in the headless PC simulator (play-sim) with a script file or inline script_lines, capturing screenshots and optional WAV audio.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "script": {"type": "string", "description": "Existing script path relative to repo root."},
                "script_lines": {"type": "string", "description": "Inline simulator script lines (pad, key, button, turn, knob, wait, shotnow)."},
                "shots_dir": {"type": "string", "description": "Screenshot output directory (default: build/mcp_sim/shots)."},
                "wav": {"type": "string", "description": "Optional WAV output path inside repo root."},
                "sd": {"type": "string", "description": "Optional existing FAT32 SD image path inside repo root."},
                "skin": {"type": "string", "description": "Optional existing simulator skin file path inside repo root."},
                "timeout": {"type": "integer", "description": "Timeout in seconds (1-180, default 30)."},
            },
        },
        "handler": _tool_sim_run,
    },
]

TOOL_MAP = {t["name"]: t for t in TOOLS}


def _send(msg: dict[str, Any]) -> None:
    sys.stdout.write(json.dumps(msg, separators=(",", ":")) + "\n")
    sys.stdout.flush()


def _error(req_id: Any, code: int, message: str) -> dict[str, Any]:
    return {"jsonrpc": "2.0", "id": req_id, "error": {"code": code, "message": message}}


def handle_request(req: dict[str, Any]) -> dict[str, Any] | None:
    method = req.get("method")
    req_id = req.get("id")
    params = req.get("params") or {}

    if req_id is None:
        return None  # JSON-RPC notification

    if method == "initialize":
        proto = params.get("protocolVersion") or SUPPORTED_PROTOCOL
        return {
            "jsonrpc": "2.0",
            "id": req_id,
            "result": {
                "protocolVersion": proto if isinstance(proto, str) else SUPPORTED_PROTOCOL,
                "capabilities": {"tools": {}},
                "serverInfo": {"name": SERVER_NAME, "version": SERVER_VERSION},
            },
        }
    if method == "ping":
        return {"jsonrpc": "2.0", "id": req_id, "result": {}}
    if method == "tools/list":
        listed = [
            {"name": t["name"], "description": t["description"], "inputSchema": t["inputSchema"]}
            for t in TOOLS
        ]
        return {"jsonrpc": "2.0", "id": req_id, "result": {"tools": listed}}
    if method == "tools/call":
        name = params.get("name")
        tool = TOOL_MAP.get(name)
        if not tool:
            return _error(req_id, -32602, f"unknown tool: {name!r}")
        args = params.get("arguments") or {}
        if not isinstance(args, dict):
            return _error(req_id, -32602, "arguments must be an object")
        try:
            text = tool["handler"](args)
            return {
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {"content": [{"type": "text", "text": text}], "isError": False},
            }
        except Exception as exc:
            return {
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {"content": [{"type": "text", "text": str(exc)}], "isError": True},
            }

    return _error(req_id, -32601, f"method not found: {method!r}")


def main() -> int:
    for line in sys.stdin:
        raw = line.strip()
        if not raw:
            continue
        try:
            req = json.loads(raw)
        except json.JSONDecodeError as exc:
            _send(_error(None, -32700, f"parse error: {exc}"))
            continue
        if not isinstance(req, dict):
            _send(_error(None, -32600, "invalid request"))
            continue
        resp = handle_request(req)
        if resp is not None:
            _send(resp)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
