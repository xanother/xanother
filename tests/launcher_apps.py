"""Check Electron desktop entries and x12-app without launching user apps."""
from pathlib import Path
import tempfile
import subprocess as sp
import sys
import os

from tools.x12_apps import install_app_desktops

app = Path(__file__).resolve().parents[1] / "tools/x12-app"
with tempfile.TemporaryDirectory() as folder:
    root = Path(folder)
    for name in ("obsidian", "telegram-desktop", "steam", "flatpak"):
        exe = root / name
        exe.write_text('#!/bin/sh\necho "$0" "$@" "$QT_XCB_GL_INTEGRATION" "$GALLIUM_DRIVER"\n')
        exe.chmod(0o700)
    env = dict(PATH=folder, XDG_STATE_HOME=folder)
    for name, mode, wanted in [
        ("obsidian", [], "--ozone-platform=x11"),
        ("telegram", [], "xcb_egl"),
        ("steam", [], "/steam "),
        ("obsidian", ["--vulkan"], "--use-angle=vulkan"),
        ("obsidian", ["--software"], "--disable-gpu"),
        ("telegram", ["--software"], "QT_QUICK_BACKEND=software"),
        ("steam", ["--flatpak", "--zink"], "--env=GALLIUM_DRIVER=zink"),
        ("telegram", ["--flatpak"], "--env=QT_QPA_PLATFORM=xcb"),
        ("vesktop", ["--flatpak"], "dev.vencord.Vesktop"),
        ("vesktop", ["--flatpak", "--compat"], "--disable-zero-copy"),
        ("obsidian", ["--flatpak", "--compat"], "--disable-gpu-compositing"),
        ("signal", ["--flatpak", "--compat"], "org.signal.Signal"),
        ("code", ["--flatpak", "--compat"], "com.visualstudio.code"),
        ("discord", ["--flatpak", "--compat"], "com.discordapp.Discord"),
        ("slack", ["--flatpak", "--compat"], "com.slack.Slack"),
        ("vesktop", ["--flatpak", "--software"], "--disable-gpu"),
        ("obsidian", ["--flatpak", "--vulkan"], "md.obsidian.Obsidian")]:
        result = sp.check_output([sys.executable,app,name,*mode],env=env,text=True)
        log = Path(result.strip().split(" ",1)[1])
        body = log.read_text()
        assert wanted in body and not log.stat().st_mode & 0o077, body
        assert "--no-sandbox" not in body
        if "--software" not in mode and "--compat" not in mode:
            assert "--disable-gpu" not in body and "QT_QUICK_BACKEND=software" not in body
    for args in (["steam","--vulkan"], ["obsidian","--software","--gpu"]):
        assert sp.run([sys.executable,app,*args],env=env,capture_output=True).returncode == 2

    data_dirs = root / "system"
    source = data_dirs / "applications"
    menus = root / "menus"
    source.mkdir(parents=True)
    menus.mkdir()
    (source / "code.desktop").write_text(
        '[Desktop Entry]\nName=Visual Studio Code\nDBusActivatable=true\nActions=new;\n'
        'Exec="/opt/Visual Studio Code/code" --open-url %U\n'
        '[Desktop Action new]\nName=New Window\nExec=code --new-window %F\n')
    (source / "dev.vencord.Vesktop.desktop").write_text(
        '[Desktop Entry]\nName=Vesktop\nIcon=dev.vencord.Vesktop\n'
        'Exec=/usr/bin/flatpak run --file-forwarding dev.vencord.Vesktop @@u %U @@\n')
    (source / "org.telegram.desktop.desktop").write_text(
        '[Desktop Entry]\nName=Telegram\nDBusActivatable=true\nActions=quit;\n'
        'Exec=/usr/bin/flatpak run --file-forwarding org.telegram.desktop -- @@u %U @@\n'
        '[Desktop Action quit]\nName=Quit\nExec=flatpak run org.telegram.desktop -quit\n')
    (source / "com.obsproject.Studio.desktop").write_text(
        '[Desktop Entry]\nName=OBS Studio\nExec=obs --minimize-to-tray\n')
    (source / "steam.desktop").write_text(
        '[Desktop Entry]\nName=Steam\nActions=library;\n'
        'Exec=env LD_PRELOAD=/usr/lib/extest/libextest.so:/usr/lib64/extest/libextest.so /usr/bin/steam %U\n'
        '[Desktop Action library]\nName=Library\n'
        'Exec=env LD_PRELOAD=/games/overlay.so:/usr/lib64/extest/libextest.so STEAM_DEBUG=1 steam steam://open/games\n')
    (source / "com.valvesoftware.Steam.desktop").write_text(
        '[Desktop Entry]\nName=Steam\n'
        'Exec=flatpak run --file-forwarding com.valvesoftware.Steam @@u %U @@\n')
    (source / "firefox.desktop").write_text('[Desktop Entry]\nName=Firefox\nExec=firefox %u\n')
    (source / "org.mozilla.firefox.desktop").write_text(
        '[Desktop Entry]\nName=Firefox\nExec=flatpak run --file-forwarding org.mozilla.firefox @@u %U @@\n')
    (source / "other.desktop").write_text('[Desktop Entry]\nExec=sample-game\n')
    (source / "terminal.desktop").write_text("[Desktop Entry]\nCategories=TerminalEmulator;\nExec=xterm\n")
    groups = install_app_desktops(menus, root / "user", str(data_dirs), root)
    assert groups == ["menu-0"]
    assert f'"XAUTHORITY={root}/menu-0.auth" sample-game' in (menus / "other.desktop").read_text()
    assert {path.name for path in menus.iterdir()} == {
        "other.desktop",
        "code.desktop", "dev.vencord.Vesktop.desktop",
        "org.telegram.desktop.desktop", "com.obsproject.Studio.desktop",
        "steam.desktop", "com.valvesoftware.Steam.desktop",
        "firefox.desktop", "org.mozilla.firefox.desktop",
    }
    flags = "--ozone-platform=x11 --enable-angle-features=disableSyncControlSupport"
    code = (menus / "code.desktop").read_text()
    assert f'XAUTHORITY={root}/code.auth' in code and 'DBusActivatable=false' in code
    assert f'"/opt/Visual Studio Code/code" {flags} --open-url %U' in code
    assert f'code {flags} --new-window %F' in code
    vesktop = (menus / "dev.vencord.Vesktop.desktop").read_text()
    assert f'XAUTHORITY={root}/vesktop.auth' in vesktop and 'Name=Vesktop' in vesktop
    assert f'dev.vencord.Vesktop {flags} @@u %U @@' in vesktop
    telegram = (menus / "org.telegram.desktop.desktop").read_text()
    assert telegram.count('--env=QT_QPA_PLATFORM=xcb') == 2
    assert 'Name=Telegram' in telegram and 'DBusActivatable=false' in telegram
    assert 'org.telegram.desktop -- @@u %U @@' in telegram
    assert 'org.telegram.desktop -quit' in telegram
    obs = (menus / "com.obsproject.Studio.desktop").read_text()
    assert 'Name=OBS Studio' in obs
    assert f'"XAUTHORITY={root}/capture.auth" QT_QPA_PLATFORM=xcb obs --minimize-to-tray' in obs
    steam = (menus / "steam.desktop").read_text()
    assert f'Exec=/usr/bin/env "XAUTHORITY={root}/steam.auth" /usr/bin/steam %U' in steam
    assert 'LD_PRELOAD=/games/overlay.so STEAM_DEBUG=1 steam steam://open/games' in steam
    assert 'libextest.so' not in steam and 'Name=Steam' in steam
    flatpak_steam = (menus / "com.valvesoftware.Steam.desktop").read_text()
    assert f'XAUTHORITY={root}/steam.auth' in flatpak_steam
    assert '--socket=x11 --nosocket=wayland --share=ipc com.valvesoftware.Steam @@u %U @@' in flatpak_steam
    assert 'MOZ_USE_XINPUT2=0 firefox %u' in (menus / "firefox.desktop").read_text()
    assert '--env=MOZ_USE_XINPUT2=0 org.mozilla.firefox @@u %U @@' in (
        menus / "org.mozilla.firefox.desktop").read_text()
print("Application launchers PASS")
