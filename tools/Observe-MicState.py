"""按两次 Fn 麦克风键，观察 Windows 默认麦克风的静音状态是否跟着改变。

脚本只读取状态，不修改静音或指示灯。需要有已构建的 build/honormanager.exe。
"""

from datetime import datetime
import json
from pathlib import Path
import subprocess
import sys
import threading
import time


WORKSPACE = Path(__file__).resolve().parent.parent
CLI = WORKSPACE / "build" / "honormanager.exe"
SAMPLE_SECONDS = 0.15


def now():
    return datetime.now().astimezone().isoformat(timespec="milliseconds")


class Sampler(threading.Thread):
    def __init__(self, log):
        super().__init__(daemon=True)
        self.log = log
        self.lock = threading.Lock()
        self.stop = threading.Event()
        self.stage = "baseline"
        self.states = []
        self.failures = 0

    def write(self, **entry):
        with self.lock:
            self.log.write(json.dumps(entry, ensure_ascii=False) + "\n")
            self.log.flush()

    def set_stage(self, stage):
        with self.lock:
            self.stage = stage

    def state_order(self):
        order = []
        for state in self.states:
            if not order or state != order[-1]:
                order.append(state)
        return order

    def run(self):
        last = None
        while not self.stop.is_set():
            started = time.monotonic()
            returncode = None
            try:
                result = subprocess.run(
                    [str(CLI), "--direct", "audio", "mic", "get"],
                    capture_output=True,
                    text=True,
                    encoding="utf-8",
                    errors="replace",
                    timeout=4,
                    creationflags=subprocess.CREATE_NO_WINDOW,
                )
                returncode = result.returncode
                value = result.stdout.strip()
                ok = returncode == 0 and value in ("muted", "unmuted")
                error = None if ok else (result.stderr.strip() or f"exit {returncode}")
            except (OSError, subprocess.SubprocessError) as exception:
                value, ok, error = None, False, str(exception)
            with self.lock:
                stage = self.stage
                if ok:
                    self.states.append(value)
                else:
                    self.failures += 1
                changed = ok and last is not None and value != last
                if changed or not ok:
                    print(
                        f"[{datetime.now():%H:%M:%S}] "
                        + (f"{last} -> {value}" if changed else f"读取失败：{error}"),
                        flush=True,
                    )
                if ok:
                    last = value
            self.write(
                time=now(),
                stage=stage,
                event=(
                    "transition" if changed else "sample" if ok else "read_error"
                ),
                state=value,
                returncode=returncode,
                error=error,
            )
            elapsed = time.monotonic() - started
            self.stop.wait(max(0, SAMPLE_SECONDS - elapsed))


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    if not CLI.is_file():
        raise SystemExit(f"未找到 {CLI}，请先构建项目。")
    folder = (
        WORKSPACE
        / "build-observations"
        / f"MicState-{datetime.now():%Y%m%d-%H%M%S-%f}"
    )
    folder.mkdir(parents=True)
    path = folder / "mic-state.jsonl"
    print(f"Capture folder: {folder}", flush=True)
    log = path.open("w", encoding="utf-8")
    sampler = Sampler(log)
    completed = False
    try:
        sampler.start()
        print("先不要按键。按 Enter 开始记录。", flush=True)
        input()
        sampler.set_stage("await_mic_1")
        print(
            "现在按一次 Fn 麦克风键，等指示灯和屏幕图标稳定后按 Enter。",
            flush=True,
        )
        input()
        sampler.set_stage("between")
        print("确认稳定后，再按一次 Fn 麦克风键恢复原状态，然后按 Enter。", flush=True)
        input()
        sampler.set_stage("done")
        time.sleep(0.3)
        completed = True
    except (KeyboardInterrupt, EOFError):
        print("已提前结束。")
    finally:
        sampler.stop.set()
        sampler.join(timeout=5)
        summary = {
            "event": "summary",
            "completed": completed,
            "samples": len(sampler.states),
            "read_failures": sampler.failures,
            "states_in_order": sampler.state_order(),
        }
        sampler.write(time=now(), stage="summary", **summary)
        log.close()
    print(
        "采集完成。" if completed else "采集未完成，部分结果仍保留。",
        flush=True,
    )
    print("读取汇总：" + (" -> ".join(sampler.state_order()) or "无"), flush=True)
    print(f"Capture folder: {folder}", flush=True)


if __name__ == "__main__":
    main()
