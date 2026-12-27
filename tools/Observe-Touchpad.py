"""观察荣耀电脑管家与 347D:7853 触控板之间的 HID 报文。"""

import argparse
from collections import Counter
import ctypes
import json
from datetime import datetime
from pathlib import Path
import threading
import winreg


SETTINGS = {
    "haptics": "振动强度",
    "pressure": "按压力度",
    "brightness": "左边缘调亮度",
    "volume": "右边缘调音量",
    "quick-settings": "双指打开快速设置",
    "corners": "角落最小化／关闭窗口",
}
DEFAULT_PROCESSES = {"mbamessagecenter", "magictouchpadsettingui"}


def windows_touchpad_status():
    """Read Windows 11 TOUCHPAD_PARAMETERS_V1 without writing any settings."""
    parameters = (ctypes.c_uint32 * 11)(1)
    query = ctypes.WinDLL("user32", use_last_error=True).SystemParametersInfoW
    query.argtypes = (ctypes.c_uint, ctypes.c_uint, ctypes.c_void_p, ctypes.c_uint)
    query.restype = ctypes.c_int
    if not query(0x00AE, ctypes.sizeof(parameters), parameters, 0):
        raise OSError(ctypes.get_last_error(), "SPI_GETTOUCHPADPARAMETERS")

    # The first flag word contains detected hardware capabilities. Windows can
    # populate the setting fields with defaults even for unsupported hardware.
    capabilities = parameters[3]
    feedback = bool(capabilities & (1 << 5))
    click_force = bool(capabilities & (1 << 6))
    return {
        "precision_touchpad_present": bool(capabilities & 1),
        "max_contacts": parameters[1],
        "feedback_supported": feedback,
        "click_force_supported": click_force,
        "feedback_enabled": bool(parameters[4] & (1 << 1)) if feedback else None,
        "feedback_intensity": parameters[7] if feedback else None,
        "click_force_sensitivity": parameters[8] if click_force else None,
    }


def cached_settings():
    """Read only numeric values under the dedicated PC Manager touchpad settings key."""
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, r"SOFTWARE\PCManager\TouchPadSetting") as key:
            count = winreg.QueryInfoKey(key)[1]
            values = {}
            for index in range(count):
                name, value, kind = winreg.EnumValue(key, index)
                if kind in (winreg.REG_DWORD, winreg.REG_QWORD):
                    values[name] = value
            return values
    except OSError:
        return None


def observe_setting(label, mark):
    mark("initial_reopen")
    original = input(
        f"先离开再打开触控板设置，不改动选项。输入「{label}」当前显示值，"
        "例如「低」或「开启」。找不到则按 Enter 结束："
    ).strip()
    if not original:
        return
    mark("initial_value", value=original)
    try:
        mark("change")
        changed = input(f"只改「{label}」到另一个值，待界面稳定后输入改后的值：").strip()
        if not changed or changed == original:
            print("未记录到不同的值。", flush=True)
            return
        mark("changed_value", value=changed)
        mark("changed_reopen")
        displayed = input("离开再打开该页，不改选项。输入重新打开后显示的值，未知可留空：").strip()
        mark("changed_reopen_value", value=displayed)
    finally:
        mark("restore")
        input(f"请把「{label}」恢复为「{original}」，等界面稳定后按 Enter：")
        mark("restore_confirmed", value=original)
    mark("restored_reopen")
    displayed = input("最后离开再打开该页，不改选项。输入显示值，未知可留空：").strip()
    mark("restored_reopen_value", value=displayed)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--setting", choices=SETTINGS, default="haptics", help="默认采集振动强度，需要荣耀设置页提供此选项")
    modes.add_argument("--windows-status", action="store_true", help="只读取 Windows 触摸板能力，无需 Frida")
    parser.add_argument("--pid", type=int, action="append", default=[], help="仅附加到指定的荣耀进程，可重复")
    args = parser.parse_args()
    if args.windows_status:
        try:
            print(json.dumps(windows_touchpad_status(), indent=2))
        except OSError as error:
            raise SystemExit(f"无法读取 Windows 触摸板能力：{error}") from error
        return

    try:
        import frida
    except ImportError as error:
        raise SystemExit("未找到 Frida。请使用此前运行 WMI 采集脚本的 Python，或运行 python -m pip install frida。") from error

    workspace = Path(__file__).resolve().parent.parent
    folder = workspace / "build-observations" / f"TouchpadHid-{datetime.now():%Y%m%d-%H%M%S-%f}"
    folder.mkdir(parents=True)
    source = Path(__file__).with_suffix(".js").read_text(encoding="utf-8")
    device = frida.get_local_device()
    stop = threading.Event()
    ready = threading.Event()
    lock = threading.Lock()
    sessions = {}
    counts = Counter()
    stage = "setup"

    print(f"Capture folder: {folder}", flush=True)
    with (folder / "touchpad-hid.jsonl").open("w", encoding="utf-8") as log:
        def record(payload):
            with lock:
                entry = {
                    "time": datetime.now().astimezone().isoformat(timespec="milliseconds"),
                    "stage": stage,
                    **payload,
                }
                log.write(json.dumps(entry, ensure_ascii=False) + "\n")
                log.flush()
                if payload.get("event") == "report_request":
                    counts[(stage, payload["operation"])] += 1
                elif payload.get("response") is not None:
                    counts[(stage, "captured_response")] += 1

        def mark(name, **details):
            nonlocal stage
            with lock:
                stage = name
            record({"event": "marker", "setting": args.setting, "pc_manager_registry": cached_settings(), **details})

        def handle_message(pid, name, message):
            payload = message.get("payload") if message["type"] == "send" else {
                "event": "observer_error", "error": message.get("description", "Agent error"),
            }
            record({"pid": pid, "process": name, **payload})
            if payload["event"] == "ready":
                print(f"Ready: {name} (PID {pid})", flush=True)
                ready.set()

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
                        session = None
                        try:
                            session = device.attach(pid)
                            script = session.create_script(source)
                            script.on("message", lambda message, _data, pid=pid, name=name: handle_message(pid, name, message))
                            script.load()
                            sessions[pid] = (session, script)
                        except Exception as error:
                            if session is not None and not session.is_detached:
                                session.detach()
                            record({"event": "attach_error", "pid": pid, "process": name, "error": str(error)})
                            print(f"无法附加 {name} (PID {pid})：{error}", flush=True)
                    for pid in list(sessions):
                        if sessions[pid][0].is_detached:
                            del sessions[pid]
                except Exception as error:
                    record({"event": "enumeration_error", "error": str(error)})
                stop.wait(1)

        watcher = threading.Thread(target=watch)
        watcher.start()
        try:
            print("请打开荣耀电脑管家的触控板设置，等脚本显示 Ready。先别改动设置。", flush=True)
            if not ready.wait(60):
                raise SystemExit("60 秒内没有附加到荣耀触控板进程。请在管理员 PowerShell 中重试，或用 --pid 指定进程。")
            observe_setting(SETTINGS[args.setting], mark)
        except (KeyboardInterrupt, EOFError):
            print("已结束采集。如果刚更改过选项，请在电脑管家中恢复原值。", flush=True)
        finally:
            stop.set()
            watcher.join()
            for session, _script in sessions.values():
                if not session.is_detached:
                    try:
                        session.detach()
                    except Exception:
                        pass
            record({"event": "summary", "counts": [
                {"stage": step, "operation": operation, "count": count}
                for (step, operation), count in sorted(counts.items())
            ]})
            if not counts:
                print("没有捕获到目标触控板的 HID 报文。进程附加结果仍保存在日志里。", flush=True)
            print(f"Capture folder: {folder}", flush=True)


if __name__ == "__main__":
    main()
