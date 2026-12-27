"""在电脑管家里切换麦克风与键盘背光时，采集底层请求和返回。"""

import argparse
from collections import Counter
from datetime import datetime
import json
from pathlib import Path
import re
import threading
import time


DEFAULT_PROCESSES = {
    "pcmanager",
    "pcmanagertray",
    "pcmanagermainservice",
    "osd_daemon",
    "controlcentertrayui",
    "messagecenterui",
    "hnperformancecenter",
    "mbamessagecenter",
    "mbamonitorservice",
    "mbalogsampleservice",
    "rtkauduservice64",
    "rtkbtmanserv",
    "ravbg64",
}
RELEVANT_NAME = re.compile(
    r"honor|pcmanager|hunter|osd|controlcenter|messagecenter|mbam|hnperformance|realtek|rtk|ravbg",
    re.IGNORECASE,
)

MICROPHONE_STAGES = [
    ("mic_before", "先保持麦克风当前状态，不要按麦克风功能键。按 Enter 建立基线。"),
    (
        "mic_toggle_1",
        "现在按一次麦克风的 Fn 功能键，切换麦克风状态。"
        "不要用系统声音设置。等指示灯稳定后按 Enter。",
    ),
    (
        "mic_toggle_2",
        "再按一次麦克风的 Fn 功能键，回到最开始的状态。"
        "等指示灯稳定后按 Enter。",
    ),
]
BACKLIGHT_STAGES = [
    (
        "backlight_before",
        "打开电脑管家的键盘背光灯设置，先不要改动选项。按 Enter 建立基线。",
    ),
    (
        "backlight_manual",
        "把键盘背光改为一个非自动的固定模式，例如常亮或高亮。"
        "等生效后按 Enter。",
    ),
    (
        "backlight_set_auto",
        "现在把键盘背光改为「自动」。等生效后按 Enter。",
    ),
    (
        "backlight_restore",
        "把键盘背光恢复成开始时选中的模式。"
        "如果开始就是自动，并且现在已经回到自动，直接按 Enter。",
    ),
]
MODES = {
    "all": MICROPHONE_STAGES + BACKLIGHT_STAGES,
    "mic": MICROPHONE_STAGES,
    "backlight": BACKLIGHT_STAGES,
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--mode",
        choices=MODES,
        default="all",
        help="all 先采集麦克风再采集键盘背光（默认），也可只选 mic 或 backlight",
    )
    parser.add_argument(
        "--pid",
        type=int,
        action="append",
        default=[],
        help="仅附加到指定的荣耀进程，可重复；通常由电脑管家界面发起设置时无需指定",
    )
    args = parser.parse_args()

    try:
        import frida
    except ImportError as error:
        raise SystemExit(
            "未找到 Frida。请使用此前运行 WMI 采集脚本的 Python，"
            "或运行 python -m pip install frida。"
        ) from error

    workspace = Path(__file__).resolve().parent.parent
    folder = workspace / "build-observations" / f"MicBacklight-{datetime.now():%Y%m%d-%H%M%S-%f}"
    folder.mkdir(parents=True)
    sources = [
        ("wmi", "Observe-HunterWmi.js"),
        ("io", "Observe-HardwareIO.js"),
    ]
    source_text = {
        kind: (Path(__file__).parent / filename).read_text(encoding="utf-8")
        for kind, filename in sources
    }
    device = frida.get_local_device()
    stop = threading.Event()
    ready = threading.Event()
    lock = threading.Lock()
    sessions = {}
    counts = Counter()
    stage = "setup"

    print(f"Capture folder: {folder}", flush=True)
    with (folder / "mic-backlight.jsonl").open("w", encoding="utf-8") as log:
        def record(payload):
            with lock:
                entry = {
                    "time": datetime.now().astimezone().isoformat(timespec="milliseconds"),
                    "stage": stage,
                    **payload,
                }
                log.write(json.dumps(entry, ensure_ascii=False) + "\n")
                log.flush()
                kind = payload.get("observer")
                event = payload.get("event")
                if kind == "wmi" and event in ("call", "result"):
                    counts[(stage, "wmi_" + event)] += 1
                elif kind == "io" and event in (
                    "ioctl_call",
                    "ioctl_result",
                    "win32_ioctl_call",
                    "win32_ioctl_result",
                ):
                    counts[(stage, event)] += 1

        def mark(name, **details):
            nonlocal stage
            with lock:
                stage = name
            record({"event": "marker", "mode": args.mode, **details})

        def handle_message(pid, name, kind, message):
            if message.get("type") == "send":
                payload = message.get("payload") or {}
            else:
                payload = {
                    "event": "observer_error",
                    "error": message.get("description", "Agent error"),
                }
            record({"pid": pid, "process": name, "observer": kind, **payload})
            event = payload.get("event")
            if event in ("ready", "io_ready"):
                label = "WMI" if kind == "wmi" else "IO"
                print(f"Ready [{label}]: {name} (PID {pid})", flush=True)
                ready.set()
            elif event == "attach_error":
                print(f"无法附加 {name} (PID {pid})：{payload.get('error')}", flush=True)
            elif kind == "wmi" and event == "call":
                print(f"[{stage}] WMI 请求: {payload.get('input')}", flush=True)
            elif kind == "wmi" and event == "result":
                print(
                    f"[{stage}] WMI 返回: hr={payload.get('hr')} output={payload.get('output')}",
                    flush=True,
                )
            elif kind == "io" and event in ("ioctl_call", "win32_ioctl_call"):
                print(
                    f"[{stage}] IOCTL 请求 {payload.get('name')} {payload.get('code')}: "
                    f"{payload.get('input')}",
                    flush=True,
                )
            elif kind == "io" and event in ("ioctl_result", "win32_ioctl_result"):
                print(
                    f"[{stage}] IOCTL 返回 {payload.get('name')} {payload.get('code')}: "
                    f"status={payload.get('status')} output={payload.get('output')}",
                    flush=True,
                )

        def attach(pid, name):
            session = None
            loaded = []
            try:
                session = device.attach(pid)
                for kind, _filename in sources:
                    script = None
                    try:
                        script = session.create_script(source_text[kind])
                        script.on(
                            "message",
                            lambda message, _data, pid=pid, name=name, kind=kind:
                                handle_message(pid, name, kind, message),
                        )
                        script.load()
                        loaded.append(script)
                    except Exception as error:
                        record({
                            "pid": pid,
                            "process": name,
                            "observer": kind,
                            "event": "attach_error",
                            "error": str(error),
                        })
                        print(f"无法加载 {kind} 观察器到 {name} (PID {pid})：{error}", flush=True)
                if loaded:
                    sessions[pid] = (session, loaded, name)
                elif session is not None and not session.is_detached:
                    session.detach()
            except Exception as error:
                if session is not None and not session.is_detached:
                    session.detach()
                record({
                    "pid": pid,
                    "process": name,
                    "event": "attach_error",
                    "error": str(error),
                })
                print(f"无法附加 {name} (PID {pid})：{error}", flush=True)

        def watch():
            attempted = set()
            while not stop.is_set():
                try:
                    if args.pid:
                        processes = {pid: f"PID {pid}" for pid in args.pid}
                    else:
                        processes = {
                            proc.pid: proc.name for proc in device.enumerate_processes()
                            if Path(proc.name).stem.casefold() in DEFAULT_PROCESSES
                        }
                    attempted.intersection_update(processes)
                    for pid, name in processes.items():
                        if stop.is_set() or pid in attempted:
                            continue
                        attempted.add(pid)
                        attach(pid, name)
                    for pid in list(sessions):
                        session, _scripts, name = sessions[pid]
                        if session.is_detached:
                            del sessions[pid]
                            record({"pid": pid, "process": name, "event": "detached"})
                except Exception as error:
                    record({"event": "enumeration_error", "error": str(error)})
                stop.wait(1)

        watcher = threading.Thread(target=watch, daemon=True)
        watcher.start()
        try:
            print("请打开荣耀电脑管家。脚本附加成功后会显示 Ready。", flush=True)
            if not ready.wait(60):
                print("当前相关进程：", flush=True)
                for proc in device.enumerate_processes():
                    if RELEVANT_NAME.search(proc.name):
                        print(f"  {proc.name} (PID {proc.pid})", flush=True)
                raise SystemExit(
                    "60 秒内没有附加到目标进程。请用管理员 PowerShell 运行，"
                    "或用 --pid 指定上面列出的进程。"
                )
            print(
                "采集已开始。每个步骤只做提示里的操作，其余时间保持不动。"
                "可用 Ctrl+C 提前结束。",
                flush=True,
            )
            for name, prompt in MODES[args.mode]:
                mark(name, prompt=prompt)
                input(f"\n[{name}] {prompt}")
                time.sleep(0.5)
                mark(name + "_done")
            print("\n采集完成。", flush=True)
        except (KeyboardInterrupt, EOFError):
            print("\n已提前结束采集。", flush=True)
        finally:
            stop.set()
            watcher.join(timeout=5)
            for session, _scripts, _name in list(sessions.values()):
                if not session.is_detached:
                    try:
                        session.detach()
                    except Exception:
                        pass
            record({
                "event": "summary",
                "counts": [
                    {"stage": step, "operation": operation, "count": count}
                    for (step, operation), count in sorted(counts.items())
                ],
            })
            if not counts:
                print(
                    "没有捕获到 WMI 或设备 IOCTL 调用。进程附加结果仍保存在日志里。",
                    flush=True,
                )
            elif args.mode in ("all", "backlight"):
                print(
                    "如果提前结束或没有恢复原设置，请在电脑管家里改回去。",
                    flush=True,
                )
            print(f"Capture folder: {folder}", flush=True)


if __name__ == "__main__":
    main()
