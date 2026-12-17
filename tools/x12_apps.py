# SPDX-License-Identifier: MIT
"""Applications supported by the X12 session launcher."""

import re
import shutil
from pathlib import Path


APPS = {
    # display name, native executables, Flatpak application ID
    "discord": ("Discord", ("discord",), "com.discordapp.Discord"),
    "signal": ("Signal", ("signal-desktop",), "org.signal.Signal"),
    "code": ("Visual Studio Code", ("code",), "com.visualstudio.code"),
    "firefox": ("Firefox", ("firefox",), "org.mozilla.firefox"),
    "slack": ("Slack", ("slack",), "com.slack.Slack"),
    "obsidian": ("Obsidian", ("obsidian",), "md.obsidian.Obsidian"),
    "telegram": ("Telegram", ("telegram-desktop", "Telegram"), "org.telegram.desktop"),
    "vesktop": ("Vesktop", ("vesktop",), "dev.vencord.Vesktop"),
    "obs": ("OBS Studio", ("obs",), "com.obsproject.Studio"),
    "steam": ("Steam", ("steam",), "com.valvesoftware.Steam"),
}
ELECTRON = ("discord", "signal", "code", "slack", "obsidian", "vesktop")
APP_GROUPS = tuple(name for name in APPS if name != "obs")
MAX_APP_GROUPS = 1024  # X12_APP_GROUPS in x12-isolate.c
ELECTRON_X11 = "--ozone-platform=x11"
# Xx12 uses RandR/Present for display timing. ANGLE's GLX OML queries on
# this display can fail on every frame, so let Chromium use its X11 fallback.
ELECTRON_X12_SYNC = "--enable-angle-features=disableSyncControlSupport"
FLATPAK_X11 = ("--socket=x11", "--nosocket=wayland", "--share=ipc")
# GTK's XI2 scroll path in Firefox can stall after X11 focus changes.
FIREFOX_X11 = {"MOZ_USE_XINPUT2": "0"}

_DESKTOP_APPS = tuple(APPS)
_NATIVE_APP = {name: app for app in _DESKTOP_APPS for name in APPS[app][1]}
_FLATPAK_APP = {APPS[app][2]: app for app in _DESKTOP_APPS}
_DESKTOP_ARGUMENT = re.compile(r'"(?:\\.|[^"\\])*"|(?:\\.|[^\s"\\])+')


def native_binary(app):
    for name in APPS[app][1]:
        binary = shutil.which(name)
        if binary:
            return binary
    return None


def qt_x11_environment(app, flatpak):
    env = {"QT_QPA_PLATFORM": "xcb"}
    if app == "telegram" and not flatpak:
        env.update(QT_XCB_GL_INTEGRATION="xcb_egl", QSG_RHI_BACKEND="opengl")
    return env


def steam_x11_command(command, tokens, args, executable):
    """Keep the distributor's environment, excluding the Wayland XTEST shim."""
    for index in range(1, executable):
        key, _, preload = args[index].partition("=")
        if key != "LD_PRELOAD":
            continue
        libraries = re.split(r"[:\s]+", preload)
        remaining = [path for path in libraries if Path(path).name != "libextest.so"]
        if remaining == libraries:
            continue
        if executable == 2 and not any(remaining):
            return command[tokens[executable].start():]
        start, end = tokens[index].span()
        return command[:start] + "LD_PRELOAD=" + ":".join(filter(None, remaining)) + command[end:]
    return command


def desktop_exec(command, session_dir, fallback=None):
    """Keep the original Exec arguments, including desktop field codes."""
    tokens = list(_DESKTOP_ARGUMENT.finditer(command))
    args = [token.group().strip('"') for token in tokens]
    if not args:
        return command
    executable = 0
    if Path(args[0]).name == "env":
        executable = next((i for i, arg in enumerate(args[1:], 1) if "=" not in arg), len(args))
        if executable == len(args):
            return command
    name = Path(args[executable]).name
    flatpak = name == "flatpak" and args[executable + 1:executable + 2] == ["run"]
    if flatpak:
        # Exports place the app ID after Flatpak's options and before the
        # app arguments, which may contain a file-forwarding block.
        index = executable + 2
        while index < len(args) and args[index].startswith("-"):
            index += 1
        app = _FLATPAK_APP.get(args[index]) if index < len(args) else None
    else:
        index = executable
        app = _NATIVE_APP.get(name)
    if not app and fallback is None:
        return command

    env = []
    if app in ELECTRON:
        end = tokens[index].end()
        flags = f"{ELECTRON_X11} {ELECTRON_X12_SYNC}"
        command = f"{command[:end]} {flags}{command[end:]}"
    elif app in ("telegram", "obs"):
        env = [f"{key}={value}" for key, value in qt_x11_environment(app, flatpak).items()]
    elif app == "firefox":
        env = [f"{key}={value}" for key, value in FIREFOX_X11.items()]
    elif app == "steam" and not flatpak:
        command = steam_x11_command(command, tokens, args, executable)
    if flatpak and app:
        start = tokens[index].start()
        options = " ".join((*FLATPAK_X11, *(f"--env={value}" for value in env)))
        command = f"{command[:start]}{options} {command[start:]}"
        env = []
    cookie = "capture.auth" if app == "obs" else f"{app or fallback}.auth"
    authority = str(session_dir / cookie).replace("%", "%%")
    authority = re.sub(r'(["\x60$\\])', r'\\\1', authority).replace("\\", "\\\\")
    return " ".join(("/usr/bin/env", f'"XAUTHORITY={authority}"', *env, command))


def install_app_desktops(menus, data_home, data_dirs, session_dir):
    """Assign each otherwise unknown menu entry its own ordinary group."""
    groups = []
    seen = {p.name for p in (data_home / "applications").glob("*.desktop")}
    for data_dir in data_dirs.split(":"):
        if not data_dir:
            continue
        for path in (Path(data_dir) / "applications").glob("*.desktop"):
            if path.name in seen:
                continue
            seen.add(path.name)
            try:
                original = path.read_text(encoding="utf-8")
            except (OSError, UnicodeError):
                continue
            # Preserve D-Bus activation for unknown applications. The bus
            # does not inherit Exec's environment. Never group bus clients.
            # A terminal or file manager launches unrelated descendants.
            # Keep process-tree isolation for those launchers.
            launcher = re.search(r"^Categories=.*\b(?:TerminalEmulator|FileManager|System|Settings)\b|^Exec=.*\bexo-open --launch\b", original, re.M)
            fallback = None
            if (not launcher and len(groups) + len(APP_GROUPS) < MAX_APP_GROUPS and
                    not re.search(r"^DBusActivatable=true$", original, re.M)):
                fallback = f"menu-{len(groups)}"
            updated = re.sub(r"^Exec=(.*)$", lambda line: "Exec=" +
                             desktop_exec(line[1], session_dir, fallback), original, flags=re.M)
            if updated != original:
                updated = re.sub(r"^DBusActivatable=true$", "DBusActivatable=false",
                                 updated, flags=re.M)
                (menus / path.name).write_text(updated, encoding="utf-8")
                if fallback and f'/{fallback}.auth"' in updated:
                    groups.append(fallback)
    return groups
