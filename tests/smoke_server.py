"""Check startup, command routing, and DB integrity on a disposable LeviSkull server."""

import argparse
from contextlib import closing
import json
from pathlib import Path
import re
import sqlite3
import subprocess
import time


def check_database(path):
    with closing(sqlite3.connect(path.resolve(strict=True).as_uri() + "?mode=ro", uri=True)) as db:
        assert db.execute("PRAGMA application_id").fetchone() == (0x4C534B4C,)
        assert db.execute("PRAGMA user_version").fetchone() == (1,)
        assert db.execute("PRAGMA integrity_check").fetchall() == [("ok",)]
        assert db.execute("PRAGMA foreign_key_check").fetchall() == []
        assert db.execute("SELECT name FROM pragma_table_info('skins')").fetchall() == [("id",), ("payload",)]
        assert db.execute("SELECT name FROM pragma_table_info('heads')").fetchall() == [
            (key,) for key in ("dim", "x", "y", "z", "skin", "yaw", "dx", "dz")
        ]


def file_stamp(path):
    """Check the old file as filesystem metadata only; never open or parse it."""
    if path.is_file():
        stat = path.stat()
        return stat.st_size, stat.st_mtime_ns
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("server", type=Path, help="disposable BDS directory with the staged plugin")
    parser.add_argument("--locale", choices=("en", "zh"), default="en")
    parser.add_argument("--startup-timeout", type=float, default=55)
    args = parser.parse_args()
    server = args.server.resolve(strict=True)
    mod = server / "mods/LeviSkull"
    if not (mod / "LeviSkull.dll").is_file():
        parser.error("plugin not staged")
    manifest = json.loads((mod / "manifest.json").read_text(encoding="utf-8-sig"))
    metadata = manifest["extraInfo"]
    protocol = metadata["bedrockProtocol"]
    loader = metadata["levilamina"]
    database = mod / "data/leviskull.sqlite3"
    previous = mod / "data/skulls.sqlite3"
    previous_stamp = file_stamp(previous)
    log = server / "leviskull-smoke.log"

    def read_log():
        return re.sub(r"\x1b\[[0-9;]*m", "", log.read_text(encoding="utf-8", errors="replace"))

    test_problem = None
    with log.open("wb") as target:
        process = subprocess.Popen(
            [str(server / "bedrock_server_mod.exe")], cwd=server, stdin=subprocess.PIPE,
            stdout=target, stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW,
        )
        try:
            ready = False
            deadline = time.monotonic() + args.startup_timeout
            while process.poll() is None and time.monotonic() < deadline:
                output = read_log()
                if "Server started" in output and "LeviSkull ready" in output:
                    ready = True
                    break
                if "LeviSkull startup failed" in output or "Failed to load mod LeviSkull" in output:
                    break
                time.sleep(0.2)
            if process.poll() is None:
                if ready:
                    commands = ["sk help", "ensk help", "enderskull help", "leviskull help", "lsk help",
                                "sk", "sk avatar give"]
                    process.stdin.write(("\n".join(commands) + "\n").encode())
                    process.stdin.flush()
                    time.sleep(3)
                else:
                    test_problem = "server did not report LeviSkull ready"
                process.communicate(b"stop\n", timeout=18)
        except (BrokenPipeError, subprocess.TimeoutExpired) as exc:
            test_problem = str(exc)
        finally:
            if process.poll() is None:
                process.terminate()
                process.wait(timeout=10)

    text = read_log()
    help_text = "/sk — 获取自己的 Bedrock 头颅" if args.locale == "zh" else "/sk — Get your own Bedrock head"
    avatar_text = "/sk avatar [在线玩家名]" if args.locale == "zh" else "/sk avatar [online player]"
    rejection = "请在游戏内使用该指令" if args.locale == "zh" else "Run this command in-game"
    expected = {
        "BDS and loader version": f"(ProtocolVersion {protocol}) with LeviLamina-{loader}" in text,
        "fixed plugin version": manifest["version"] == "0.0.1" and "LeviSkull v0.0.1" in text,
        "plugin readiness and native packet decode": "LeviSkull ready" in text,
        "main command only": text.count(help_text) == 1,
        "operator help includes Persona options": text.count(avatar_text) == 1,
        "player-only command rejects console": text.count(rejection) == 2,
        "no plugin startup errors": "LeviSkull startup failed" not in text,
        "graceful stop": process.returncode == 0 and "Quit correctly" in text and test_problem is None,
        "old database not changed": file_stamp(previous) == previous_stamp,
    }
    try:
        check_database(database)
        expected["current SQLite identity, schema and integrity"] = True
    except (OSError, sqlite3.Error, AssertionError) as exc:
        expected["current SQLite identity, schema and integrity"] = False
        print(f"Database check: {exc}")
    for title, ok in expected.items():
        print(f"{'PASS' if ok else 'FAIL'} {title}")
    if test_problem is not None:
        print(f"Process check: {test_problem}")
    print(log)
    return 0 if all(expected.values()) else 1


if __name__ == "__main__":
    raise SystemExit(main())
