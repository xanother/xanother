"""Non-privileged tests of the direct Linux file launcher."""
from pathlib import Path
import tempfile
import subprocess as sp
import sys
import os

root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as folder:
    tmp = Path(folder)
    game = tmp / "Linux Test.x86_64"
    src = tmp / "test.c"
    src.write_text('''#include <stdlib.h>
#include <stdio.h>
#include <string.h>
int main(int argc, char **argv){
    puts("linux test");
    return !(argc==2 && !strcmp(argv[1],"one argument") && fopen("game.data","r") &&
        getenv("SDL_VIDEODRIVER") && !strcmp(getenv("SDL_VIDEODRIVER"),"x11"));
}
''')
    sp.run(["cc",str(src),"-o",str(game)],check=True)
    (tmp / "game.data").touch()
    cmd = [sys.executable, root/"tools/x12-run"]
    env = dict(os.environ, XDG_STATE_HOME=str(tmp))
    sp.run([*cmd,"--check",game],env=env,check=True)
    assert not (tmp/"x12").exists()
    if os.getuid():
        sp.run([*cmd,game,"one argument"],env=env,check=True)
        log, = (tmp/"x12").glob("app-*.log")
        assert log.read_text()=="linux test\n" and not log.stat().st_mode & 0o077
    assert sp.run([*cmd,src],env=env,capture_output=True).returncode==2
print("Native launcher: PASS")
