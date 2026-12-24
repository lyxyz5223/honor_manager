"""Temporarily observe the OEM WMI method in the local HONOR performance service."""

import argparse
import ctypes
from datetime import datetime
import json
from pathlib import Path
import subprocess
import threading

import frida


CHARGER_EVENT_WATCH = r"""
$ErrorActionPreference = 'Stop'
try {
    $scope = [System.Management.ManagementScope]::new('\\.\root\wmi')
    $scope.Connect()
    $query = [System.Management.WqlEventQuery]::new('SELECT * FROM OemWMIEvent')
    $watch = [System.Management.ManagementEventWatcher]::new($scope, $query)
    try {
        Register-ObjectEvent -InputObject $watch -EventName EventArrived -SourceIdentifier HonorChargerEvent | Out-Null
        $watch.Start()
        [Console]::WriteLine('ready')
        while ($true) {
            $notification = Wait-Event -SourceIdentifier HonorChargerEvent
            $event = $notification.SourceEventArgs.NewEvent
            try {
                $property = $event.Properties['Force']
                if ($null -ne $property -and $null -ne $property.Value) {
                    $code = [uint32]$property.Value -band 0xffff
                    if ($code -in 0x296, 0x293, 0x2c2) {
                        [Console]::WriteLine(('0x{0:X}' -f $code))
                    }
                }
            } finally {
                Remove-Event -EventIdentifier $notification.EventIdentifier
                $event.Dispose()
            }
        }
    } finally {
        $watch.Dispose()
    }
} catch {
    [Console]::WriteLine('error:' + $_.Exception.GetBaseException().Message)
}
"""


def charger_snapshot(executable):
    commands = (("power", "power"), ("charger", "charger"))
    samples = {}
    for key, command in commands:
        try:
            result = subprocess.run(
                [str(executable), "--direct", "sensors", command],
                capture_output=True, text=True, timeout=30,
            )
            samples[key] = {
                "exit_code": result.returncode,
                "output": result.stdout.strip(),
                "error": result.stderr.strip(),
            }
        except subprocess.TimeoutExpired:
            samples[key] = {"error": "Timed out reading charger diagnostics"}
    return samples


def charger_source(samples):
    power = samples["power"]
    if power.get("exit_code") != 0:
        return "unknown"
    for field in power.get("output", "").split():
        if field in {"source=ac", "source=battery"}:
            return field.split("=", 1)[1]
    return "unknown"


def fan_readback(executable, begin_stage, write):
    def capture(command):
        try:
            result = subprocess.run([str(executable), "--direct", *command],
                                    capture_output=True, text=True, timeout=30)
            return {"exit_code": result.returncode, "output": result.stdout.strip(),
                    "error": result.stderr.strip()}
        except subprocess.TimeoutExpired:
            return {"error": "Timed out reading fan diagnostics"}

    def reopen(label, expected):
        begin_stage(f"fan_readback_{label}")
        observed = input("Leave Performance Management and reopen it without touching the slider. "
                         "Enter the displayed level (1-5), or Enter if no level is shown: ").strip()
        while observed and observed not in {"1", "2", "3", "4", "5"}:
            observed = input("Enter the displayed level (1-5), or Enter if no level is shown: ").strip()
        write({"event": "fan_readback", "expected_level": expected,
               "displayed_level": int(observed) if observed else None,
               "performance": capture(("performance", "get")),
               "fan": capture(("performance", "fan", "get"))})
        return observed

    print("Stay in HUNTER with the original 200 W adapter. Continue only if all five levels are available.",
          flush=True)
    initial = reopen("initial", None)
    if not initial:
        initial = input("Enter the current level to restore it at the end, or Enter to stop: ").strip()
        if initial not in {"1", "2", "3", "4", "5"}:
            print("Stopped before changing any settings.", flush=True)
            return
    write({"event": "fan_initial_level", "level": int(initial)})
    try:
        for index, level in enumerate((1, 5, 2, 4, 3, 1), start=1):
            begin_stage(f"fan_set_{index}_{level}")
            answer = input(f"Select level {level} in PC Manager and wait for the UI, then press Enter. "
                           "Type 'done' to finish early: ").strip().casefold()
            if answer == "done":
                return
            write({"event": "fan_level_selected", "level": level})
            reopen(f"{index}_{level}", level)
    finally:
        begin_stage("fan_restore")
        input(f"Restore level {initial} in PC Manager, then press Enter: ")
        reopen("restored", int(initial))


def find_performance_service():
    # Frida can omit service processes from its enumeration on Windows.
    result = subprocess.run(
        [
            "powershell.exe", "-NoProfile", "-NonInteractive", "-Command",
            "(Get-Process -Name HnPerformanceCenter -ErrorAction SilentlyContinue).Id",
        ],
        check=True, capture_output=True, text=True, timeout=10,
    )
    pids = [int(line.strip()) for line in result.stdout.splitlines() if line.strip()]
    if len(pids) != 1:
        raise SystemExit("Expected one HnPerformanceCenter process. Open HONOR PC Manager > Performance Management.")
    return pids[0]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--fan", action="store_true", help="Observe manual fan presets in HUNTER mode")
    modes.add_argument("--fan-readback", action="store_true",
                       help="Compare all five manual fan presets when reopening Performance Management")
    modes.add_argument("--charger", action="store_true", help="Compare battery and round-plug adapter states")
    parser.add_argument("--usb-pd", action="store_true", help="Also compare a USB-C PD adapter in charger mode")
    parser.add_argument("--non-oem", action="store_true",
                        help="Also compare a known compatible third-party adapter")
    parser.add_argument("--five-levels", action="store_true",
                        help="Include levels 4 and 5, only with the original 200 W adapter")
    options = parser.parse_args()
    if options.five_levels and not options.fan:
        parser.error("--five-levels requires --fan")
    if (options.usb_pd or options.non_oem) and not options.charger:
        parser.error("--usb-pd and --non-oem require --charger")
    if not ctypes.windll.shell32.IsUserAnAdmin():
        raise SystemExit("Open PowerShell as Administrator and run the observer again.")

    pid = find_performance_service()
    device = frida.get_local_device()

    workspace = Path(__file__).resolve().parent.parent
    executable = workspace / "build" / "honormanager.exe"
    if (options.charger or options.fan_readback) and not executable.is_file():
        raise SystemExit("Build honormanager.exe in build/ before running this observation.")
    prefix = "ChargerWmi" if options.charger else "HunterFanReadback" if options.fan_readback else "HunterWmi"
    log_dir = workspace / "build-observations" / f"{prefix}-{datetime.now():%Y%m%d-%H%M%S-%f}"
    log_dir.mkdir(parents=True, exist_ok=False)
    print(f"Capture folder: {log_dir}", flush=True)
    agent = Path(__file__).with_suffix(".js").read_text(encoding="utf-8")
    lock = threading.Lock()
    ready = threading.Event()
    outcome = {}
    stage = "setup"

    with (log_dir / "wmi-calls.jsonl").open("w", encoding="utf-8") as log:
        def write(record):
            with lock:
                record["time"] = datetime.now().astimezone().isoformat(timespec="milliseconds")
                record["stage"] = stage
                log.write(json.dumps(record, ensure_ascii=False) + "\n")
                log.flush()

        def on_message(message, _data):
            record = message.get("payload") if message["type"] == "send" else {
                "event": "observer_error", "error": message.get("description", "Agent error")
            }
            write(record)
            if record["event"] in {"ready", "observer_error"}:
                outcome.update(record)
                ready.set()

        def begin_stage(name):
            nonlocal stage
            with lock:
                stage = name
            write({"event": "marker", "position": "before"})

        try:
            session = device.attach(pid)
        except Exception as error:
            raise SystemExit(f"Could not observe the HONOR performance service: {error}") from error
        script = session.create_script(agent)
        script.on("message", on_message)
        watcher = None
        listener = None
        try:
            script.load()
            if not ready.wait(15) or outcome.get("event") != "ready":
                raise SystemExit(outcome.get("error", "Timed out while attaching the WMI observer."))

            print(f"Ready: HnPerformanceCenter.exe, PID {pid}, {outcome['module']}", flush=True)
            if options.fan_readback:
                fan_readback(executable, begin_stage, write)
                return
            if options.charger:
                watcher = subprocess.Popen(
                    ["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", CHARGER_EVENT_WATCH],
                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace",
                    creationflags=subprocess.CREATE_NO_WINDOW,
                )
                watcher_ready = threading.Event()

                def log_charger_events():
                    for line in watcher.stdout:
                        value = line.strip()
                        if value:
                            write({"event": "charger_firmware_event", "value": value})
                            if value == "ready" or value.startswith("error:"):
                                print(f"Charger event observer: {value}", flush=True)
                                watcher_ready.set()

                listener = threading.Thread(target=log_charger_events)
                listener.start()
                if not watcher_ready.wait(5):
                    print("Charger event subscription is unconfirmed. Method logging is active.", flush=True)
                print("Keep PC Manager open. Use one adapter at a time and wait until the power state settles.",
                      flush=True)
                print("At each step: Enter records, 'skip' skips the step, 'done' finishes the capture.", flush=True)
                if options.usb_pd and options.non_oem:
                    print("For the USB-C comparison, keep the laptop port and cable the same if supported.",
                          flush=True)
                steps = [
                    ("barrel_initial", "Keep the original 200 W round-plug adapter connected, then press Enter"),
                    ("battery", "Disconnect the adapter, wait for Windows to report battery, then press Enter"),
                ]
                if options.usb_pd:
                    steps.extend((
                        ("usb_pd", "Connect only the reference HONOR USB-C PD adapter, then press Enter"),
                        ("battery_after_pd", "Disconnect USB-C PD and wait for battery, then press Enter"),
                    ))
                if options.non_oem:
                    steps.extend((
                        ("non_oem", "Connect only the known compatible third-party adapter, then press Enter"),
                        ("battery_after_non_oem", "Disconnect it and wait for battery, then press Enter"),
                    ))
                if options.usb_pd and options.non_oem:
                    steps.extend((
                        ("usb_pd_repeat", "Reconnect the same reference HONOR USB-C PD adapter, then press Enter"),
                        ("battery_after_pd_repeat", "Disconnect USB-C PD and wait for battery, then press Enter"),
                    ))
                steps.append(("barrel_restore", "Reconnect the 200 W round-plug adapter, wait, then press Enter"))
            elif options.fan:
                print("Stay in HUNTER mode. Use only fan levels enabled by PC Manager.", flush=True)
                limit = 5 if options.five_levels else 3
                steps = [("fan_idle", "Leave the current fan setting unchanged for a few seconds, then press Enter")]
                steps.extend(
                    (f"fan_level_{level}", f"Select fan level {level}, wait for the UI, then press Enter")
                    for level in range(1, limit + 1)
                )
                steps.append(("fan_level_1_repeat", "Select fan level 1 again, then press Enter"))
                steps.append(("fan_restore", "Restore the initial fan preset, then press Enter"))
            else:
                steps = (
                    ("baseline", "Select High Performance in PC Manager, then press Enter"),
                    ("enter_hunter", "Select HUNTER, wait for confirmation, then press Enter"),
                    ("exit_hunter", "Select High Performance again, then press Enter"),
                    ("restore", "Restore your original mode in PC Manager, then press Enter"),
                )
            for name, prompt in steps:
                begin_stage(name)
                answer = input(prompt + ": ").strip().casefold()
                if options.charger and answer in {"skip", "done"}:
                    write({"event": "marker", "position": "skipped" if answer == "skip" else "finished"})
                    if answer == "done":
                        break
                    continue
                write({"event": "marker", "position": "after"})
                if options.charger:
                    samples = charger_snapshot(executable)
                    expected_source = "battery" if name.startswith("battery") else "ac"
                    observed_source = charger_source(samples)
                    write({"event": "charger_snapshot", "expected_source": expected_source,
                           "observed_source": observed_source, **samples})
                    print(samples["charger"].get("output") or samples["charger"].get("error"), flush=True)
                    if observed_source != expected_source:
                        print(f"Power state differs from this step: expected {expected_source}, "
                              f"observed {observed_source}. The log keeps the observed state.", flush=True)
                    warning = input("PC Manager warning text, or Enter if none: ").strip()
                    write({"event": "pc_manager_warning", "text": warning})
                    if name in {"usb_pd", "non_oem"}:
                        adapter = input("Adapter brand/model and rated W from the label, or Enter if unknown: ").strip()
                        write({"event": "adapter_label", "text": adapter})
        finally:
            if watcher is not None:
                watcher.terminate()
                watcher.wait()
            if listener is not None:
                listener.join()
            try:
                script.unload()
            finally:
                session.detach()
            print(f"Capture folder: {log_dir}", flush=True)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        print("Observation stopped.")
