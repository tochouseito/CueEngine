"""Dungeon の製品 App のコピーに入力を送り、3 章のセーブとイベントを照合する。"""

import ctypes as ct
from ctypes import wintypes as wt
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time
import uuid

ui = ct.WinDLL("user32", use_last_error=True)
ui.PostMessageW.argtypes = [wt.HWND, wt.UINT, wt.WPARAM, wt.LPARAM]
ui.PostMessageW.restype = wt.BOOL
ui.GetClientRect.argtypes = [wt.HWND, ct.POINTER(wt.RECT)]
ui.GetWindowThreadProcessId.argtypes = [wt.HWND, ct.POINTER(wt.DWORD)]
ui.IsWindowVisible.argtypes = [wt.HWND]
visitor_type = ct.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)
ui.EnumWindows.argtypes = [visitor_type, wt.LPARAM]

# Windows の既知のフォルダーは環境変数を変更しても切り替わらない。
# 新規 ID は複製した起動設定とパッケージの両方に反映する。
if not __debug__:
    raise RuntimeError("Validation requires Python assertions")
source = Path(sys.argv[1]).resolve(strict=True)
root = Path(sys.argv[2]).resolve()
reference = Path(sys.argv[3]).resolve(strict=True)
local = Path(sys.argv[4]).resolve(strict=True)
if root.is_relative_to(source) or not (source / "Dungeon.exe").is_file():
    raise ValueError("Expected an independent destination and a Dungeon App")
root.mkdir(exist_ok=False)
folder = root / "App"
shutil.copytree(source, folder)
app = folder / "Dungeon.exe"
project_id = str(uuid.uuid4())
for file in ("GameStartup.cueapp", "GamePackage.cuepackage"):
    path = folder / file
    data = path.read_bytes()
    original = b"projectId=dc3f555c-2308-4fc3-a723-818f18442965"
    if data.count(original) != 1:
        raise ValueError("Unexpected Dungeon project identity")
    path.write_bytes(data.replace(original, b"projectId=" + project_id.encode("ascii")))
save = local / "CueSaves" / project_id / "0.cuesave"
if save.parent.exists():
    raise FileExistsError(save.parent)
os.environ.pop("DUNGEON_EXHIBITION", None)
print("App", app, "Save", save, flush=True)


def wait_for(test, timeout):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        result = test()
        if result:
            return result
        time.sleep(0.05)
    return None


class Session:
    def __init__(self, name):
        self.report = root / f"{name}.txt"
        self.log = None
        self.created = time.time()
        # 入力は生成した子のウィンドウだけに送る。システムの入力状態は変更しない
        start = subprocess.STARTUPINFO()
        start.dwFlags |= subprocess.STARTF_USESHOWWINDOW
        start.wShowWindow = 4  # SW_SHOWNOACTIVATE
        self.proc = subprocess.Popen([str(app)], cwd=app.parent,
                                     env={**os.environ, "LOCALAPPDATA": str(root)}, startupinfo=start)
        self.window = wait_for(self.find_window, 16)
        if not self.window:
            self.stop()
            raise RuntimeError("No game window")
        self.post(0x0007)
        self.find_log()

        if self.proc.poll() is not None:
            self.stop()
            raise RuntimeError(f"Game exited at start: {self.proc.returncode}")

    def find_log(self):
        directories = [local / "CueEngine/Dungeon/logs", root / "CueEngine/Dungeon/logs"]
        pattern = f"CueEngine-*-{self.proc.pid}-*.log"
        self.log = wait_for(lambda: next((f for directory in directories for f in directory.glob(pattern)
                                         if f.stat().st_mtime >= self.created - 1), None), 8)
        if not self.log:
            self.stop()
            raise RuntimeError(f"No log for {self.proc.pid} under {directories}")

    def log_text(self):
        return self.log.read_text(encoding="utf-8", errors="replace")

    def event(self, message, count=1, timeout=45):
        assert wait_for(lambda: self.log_text().count(message) >= count, timeout), (
            message, count, "\n".join(self.log_text().splitlines()[-25:]))
        now = time.monotonic()
        print(f"{now:.3f} {message} #{count}", flush=True)
        return now

    def find_window(self):
        matches = []

        @visitor_type
        def visit(hwnd, _):
            pid = wt.DWORD()
            ui.GetWindowThreadProcessId(hwnd, ct.byref(pid))
            if pid.value == self.proc.pid and ui.IsWindowVisible(hwnd):
                rect = wt.RECT()
                if ui.GetClientRect(hwnd, ct.byref(rect)):
                    matches.append((rect.right * rect.bottom, hwnd))
            return True

        ui.EnumWindows(visit, 0)
        return max(matches)[1] if matches else None

    def post(self, message, wparam=0, lparam=0):
        pid = wt.DWORD()
        ui.GetWindowThreadProcessId(self.window, ct.byref(pid))
        if pid.value != self.proc.pid or self.proc.poll() is not None:
            raise RuntimeError("Game window closed")
        if not ui.PostMessageW(self.window, message, wparam, lparam):
            raise ct.WinError(ct.get_last_error())

    def key(self, key, hold=0.11):
        self.post(0x0007)
        self.post(0x0100, key, 1)
        time.sleep(hold)
        self.post(0x0101, key, 0xC0000001)
        time.sleep(0.11)

    def click(self, x, y, button="left"):
        messages = {"left": (0x0201, 0x0202, 1), "right": (0x0204, 0x0205, 2),
                    "middle": (0x0207, 0x0208, 16)}
        press, release, flags = messages[button]
        rect = wt.RECT()
        assert ui.GetClientRect(self.window, ct.byref(rect))
        position = (int(y * rect.bottom) << 16) | int(x * rect.right)
        self.post(0x0007)
        self.post(0x0200, 0, position)
        time.sleep(0.08)
        self.post(press, flags, position)
        time.sleep(0.12)
        self.post(release, 0, position)
        time.sleep(0.18)

    def swing(self, count):
        for _ in range(count):
            self.click(0.50, 0.72)
            time.sleep(0.16)

    def stop(self):
        if self.log and self.log.exists():
            shutil.copyfile(self.log, self.report)
        if self.proc.poll() is None:
            window = self.find_window()
            if window:
                ui.PostMessageW(window, 0x0010, 0, 0)
            try:
                self.proc.wait(timeout=8)
            except subprocess.TimeoutExpired:
                self.proc.terminate()
                self.proc.wait(timeout=5)
        if self.report.exists():
            print(f"Run log: {self.report}", flush=True)


def checkpoint(count):
    assert wait_for(lambda: save.exists() and save.read_text().startswith(f"2 {count} "), 5), (
        count, save.read_text() if save.exists() else "missing")
    print("CHECKPOINT", save.read_text().strip(), flush=True)


def fight(session, swings):
    session.click(0.50, 0.72, "middle")
    time.sleep(0.36)
    session.swing(swings)


def begin_chapter(session, chapter):
    session.event("DungeonRun.chapter_started " + chapter)
    time.sleep(0.40)
    session.key(0x0D)


def equip(session):
    session.key(ord("E"))
    session.key(0x0D)
    session.event("DungeonRun.sword_purchased")
    session.click(0.79, 0.45)
    session.key(ord("I"))
    session.key(0x0D)
    session.event("DungeonRun.sword_equipped")
    session.key(0x1B)


def record(n):
    checkpoint(n)
    shutil.copyfile(save, root / f"{n}.txt")
    time.sleep(0.35)


def citadel(s):
    s.key(ord("W"), 2.20)
    assert "DungeonRun.gate_opened" not in s.log_text()
    s.key(ord("S"), 0.64)
    s.key(ord("A"), 1.04)
    s.event("DungeonRun.key_collected")
    s.key(ord("D"), 1.04)
    s.key(ord("W"), 1.80)
    s.event("DungeonRun.gate_opened")
    fight(s, 7)
    s.event("DungeonRun.salvage_collected", count=3)
    s.key(ord("S"), 2.95)
    s.event("DungeonRun.campaign_complete")
    s.event("DungeonRun.cleared citadel")
    record(3)
    s.key(0x0D)
    s.event("DungeonRun.ending_shown")
    time.sleep(0.45)
    s.key(0x1B)
    s.event("DungeonTitle.started", count=2)
    time.sleep(0.40)


def wait_for_title(session):
    session.event("DungeonTitle.started", timeout=120)
    # 起動処理が完了してメイン画面に切り替わるまで待つ
    time.sleep(2.5)
    session.window = session.find_window()


if sys.argv[5:] == ["--resume"]:
    # 旧 Play の第 1 章クリア時のセーブを使って、新しい製品 App で第 2 章を再開する
    seed = reference / "bronze.txt"
    save.parent.mkdir(parents=True, exist_ok=False)
    shutil.copyfile(seed, save)
    resumed = Session("resume")
    try:
        wait_for_title(resumed)
        resumed.key(ord("C"), 0.25)
        resumed.event("DungeonRun.chapter_started lower")
        assert "DungeonRun.chapter_started bronze" not in resumed.log_text()
        assert save.read_bytes() == seed.read_bytes()
    finally:
        resumed.stop()
    assert resumed.proc.returncode == 0, resumed.proc.returncode
    assert save.read_bytes() == seed.read_bytes()
    shutil.move(str(save), root / "0.cuesave")
    if not any(save.parent.iterdir()):
        save.parent.rmdir()
    print("PASS resumed lower vault from M26")
    sys.exit(0)

s = Session("continuous")
try:
    wait_for_title(s)
    s.key(0x0D, 0.25)
    begin_chapter(s, "bronze")
    equip(s)
    s.key(ord("W"), 1.58)
    s.event("DungeonRun.guide_completed")
    fight(s, 4)
    s.event("DungeonRun.salvage_collected")
    s.key(ord("S"), 1.67)
    s.event("DungeonRun.cleared bronze")
    record(1)
    s.key(0x0D)
    begin_chapter(s, "lower")
    s.key(ord("W"), 2.35)
    fight(s, 7)
    s.event("DungeonRun.guard_defeated", count=4)
    s.key(ord("D"), 0.26)
    s.key(ord("W"), 0.46)
    s.event("DungeonRun.salvage_collected", count=2)
    s.key(ord("A"), 0.26)
    s.key(ord("S"), 2.95)
    s.event("DungeonRun.cleared lower")
    record(2)
    s.key(0x0D)
    begin_chapter(s, "citadel")
    citadel(s)
    s.key(ord("C"))
    time.sleep(0.65)
    assert s.log_text().count("DungeonRun.chapter_started") == 3
    assert save.read_bytes() == (root / "3.txt").read_bytes()
    s.stop()
    assert s.proc.returncode == 0, s.proc.returncode
    errors = ["DungeonRun.checkpoint_save_failed", "[Error]", "[Fatal]", "DungeonRun.defeated"]
    assert not any(message in s.log_text() for message in errors)
    for i, stage in enumerate(["bronze", "lower", "citadel"], 1):
        assert (root / f"{i}.txt").read_bytes() == (reference / f"{stage}.txt").read_bytes(), stage
    lines = []
    for line in s.log_text().splitlines():
        for key in ("DungeonTitle.", "DungeonRun."):
            if "GameScript: " + key in line:
                lines.append(line[line.index(key):].split(" [", 1)[0].strip())
    (root / "events.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
    assert lines == (reference / "events.txt").read_text(encoding="utf-8").splitlines(), lines
    shutil.move(str(save), root / "0.cuesave")
    if not any(save.parent.iterdir()):
        save.parent.rmdir()
    print("PASS uninterrupted campaign")
finally:
    if s.proc.poll() is None:
        s.stop()
