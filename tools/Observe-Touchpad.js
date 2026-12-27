'use strict';

const kernel = Process.getModuleByName('KernelBase.dll');
const hid = Process.findModuleByName('hid.dll') || Module.load('hid.dll');
const native = (name, result, args) => new NativeFunction(hid.getExportByName(name), result, args);
const attributes = native('HidD_GetAttributes', 'uchar', ['pointer', 'pointer']);
const acquireCaps = native('HidD_GetPreparsedData', 'uchar', ['pointer', 'pointer']);
const releaseCaps = native('HidD_FreePreparsedData', 'uchar', ['pointer']);
const getCaps = native('HidP_GetCaps', 'int', ['pointer', 'pointer']);
const devices = new Map();
const pending = new Map();
const hooks = [];
const reportIoctls = new Map([
    [0x000b0191, ['set_feature', false]],
    [0x000b0192, ['get_feature', true]],
    [0x000b0195, ['set_output_report', false]],
    [0x000b01a2, ['get_input_report', true]],
]);
let sequence = 0;

function deviceFor(handle) {
    const key = handle.toString();
    if (devices.has(key)) return devices.get(key);
    if (devices.size >= 512) devices.clear();
    devices.set(key, null);
    const info = Memory.alloc(12);
    info.writeU32(12);
    if (!attributes(handle, info) || info.add(4).readU16() !== 0x347d ||
        info.add(6).readU16() !== 0x7853) return null;
    const slot = Memory.alloc(Process.pointerSize);
    if (!acquireCaps(handle, slot)) return null;
    const data = slot.readPointer();
    try {
        const caps = Memory.alloc(64);
        if (getCaps(data, caps) !== 0x00110000) return null;
        const device = {
            usage: caps.readU16(),
            usage_page: caps.add(2).readU16(),
            input_bytes: caps.add(4).readU16(),
            output_bytes: caps.add(6).readU16(),
            feature_bytes: caps.add(8).readU16(),
        };
        devices.set(key, device);
        send({event: 'collection', ...device});
        return device;
    } finally {
        releaseCaps(data);
    }
}

function hex(buffer, length) {
    if (buffer.isNull() || length < 1) return null;
    try {
        const bytes = new Uint8Array(buffer.readByteArray(Math.min(length, 512)));
        return Array.from(bytes, value => value.toString(16).padStart(2, '0')).join(' ');
    } catch (_) {
        return null;
    }
}

function hook(name, callbacks) {
    const address = kernel.findExportByName(name);
    if (!address) return;
    Interceptor.attach(address, callbacks);
    hooks.push(name);
}

function complete(operation, transferred, error, method) {
    send({
        event: 'report_result', id: operation.id, operation: operation.name,
        transferred, error, completion: method,
        response: error === 0 && operation.read && transferred !== null
            ? hex(operation.buffer, Math.min(operation.length, transferred)) : null,
    });
}

function observeReport(name, ioctl) {
    hook(name, {
        onEnter(args) {
            const code = ioctl ? args[1].toUInt32() : null;
            const type = ioctl ? reportIoctls.get(code) : [name === 'ReadFile' ? 'read' : 'write', name === 'ReadFile'];
            if (!type) return;
            const inputLength = args[ioctl ? 3 : 2].toUInt32();
            const outputLength = ioctl ? args[5].toUInt32() : (type[1] ? inputLength : 0);
            if (!ioctl && inputLength !== 33) return;
            const device = deviceFor(args[0]);
            if (!device) return;
            // Exclude ordinary touch coordinates and mouse input. Only vendor streams and
            // feature/control requests on this touchpad can be included in the capture.
            const vendor = device.usage_page === 0xff00 && device.usage === 1;
            if (!vendor && (!ioctl || type[0] === 'get_input_report' || type[0] === 'set_output_report')) return;
            const input = args[ioctl ? 2 : 1];
            const output = args[ioctl ? 4 : 1];
            const outgoing = type[1] ? null : inputLength ? hex(input, inputLength) : hex(output, outputLength);
            this.operation = {
                id: ++sequence, name: type[0], read: type[1], buffer: output, length: outputLength,
                handle: args[0].toString(), count: args[ioctl ? 6 : 3], overlapped: args[ioctl ? 7 : 4],
            };
            send({
                event: 'report_request', id: this.operation.id, operation: type[0], api: name, ioctl: code,
                usage_page: device.usage_page, usage: device.usage,
                input_bytes: inputLength, output_bytes: outputLength,
                request: outgoing, report_id_hint: ioctl && type[1] ? hex(output, Math.min(1, outputLength)) : null,
            });
        },
        onLeave(result) {
            const op = this.operation;
            if (!op) return;
            const error = result.toInt32() ? 0 : this.lastError;
            if (error === 997 && !op.overlapped.isNull()) {
                if (pending.size >= 512) pending.delete(pending.keys().next().value);
                pending.set(op.overlapped.toString(), op);
                return;
            }
            let count = null;
            if (error === 0) {
                if (!op.count.isNull()) count = op.count.readU32();
                else if (!op.overlapped.isNull()) count = op.overlapped.add(Process.pointerSize).readU32();
            }
            complete(op, count, error, name);
        },
    });
}

observeReport('ReadFile', false);
observeReport('WriteFile', false);
observeReport('DeviceIoControl', true);

for (const name of ['GetOverlappedResult', 'GetOverlappedResultEx']) {
    hook(name, {
        onEnter(args) {
            this.key = args[1].toString();
            this.count = args[2];
        },
        onLeave(result) {
            const op = pending.get(this.key);
            if (!op) return;
            const error = result.toInt32() ? 0 : this.lastError;
            if ([258, 996, 192].includes(error)) return;
            pending.delete(this.key);
            complete(op, error === 0 ? this.count.readU32() : null, error, name);
        },
    });
}

hook('GetQueuedCompletionStatus', {
    onEnter(args) {
        this.count = args[1];
        this.overlapped = args[3];
    },
    onLeave(result) {
        if (this.overlapped.isNull() || !pending.size) return;
        const key = this.overlapped.readPointer().toString();
        const op = pending.get(key);
        if (!op) return;
        pending.delete(key);
        const error = result.toInt32() ? 0 : this.lastError;
        complete(op, error === 0 ? this.count.readU32() : null, error, 'GetQueuedCompletionStatus');
    },
});

hook('GetQueuedCompletionStatusEx', {
    onEnter(args) {
        this.entries = args[1];
        this.capacity = args[2].toUInt32();
        this.removed = args[3];
    },
    onLeave(result) {
        if (!result.toInt32() || !pending.size) return;
        const size = Process.pointerSize;
        const count = Math.min(this.removed.readU32(), this.capacity);
        for (let i = 0; i < count; ++i) {
            const entry = this.entries.add(i * size * 4);
            const key = entry.add(size).readPointer().toString();
            const op = pending.get(key);
            if (!op) continue;
            pending.delete(key);
            const status = entry.add(2 * size).readS32();
            complete(op, status >= 0 ? entry.add(3 * size).readU32() : null,
                status >= 0 ? 0 : status, 'GetQueuedCompletionStatusEx');
        }
    },
});

hook('CloseHandle', {
    onEnter(args) { this.key = args[0].toString(); },
    onLeave(result) {
        if (!result.toInt32()) return;
        devices.delete(this.key);
        for (const [key, operation] of pending) {
            if (operation.handle === this.key) pending.delete(key);
        }
    },
});

send({event: 'ready', hooks});
