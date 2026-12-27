'use strict';

// Diagnostic only: record device IOCTLs without changing the caller's buffers.
// WMI calls are captured separately by Observe-HunterWmi.js.
const ntdll = Process.getModuleByName('ntdll.dll');
const kernel32 = Process.getModuleByName('kernel32.dll');
const watched = new Map();
let sequence = 0;

const interesting = new RegExp([
    'hnos2ec', 'os2ec', 'honor',
    '\\\\device\\\\(?:hsa|hid|usb|i2c|acpi|wmiacpi|hdaudio|realtek|rtk|intelaudio|audioendpoint)',
    '\\\\(?:hid|usb|acpi|hdaudio|hda|realtek|rtk|intelaudio)#',
].join('|'), 'i');

function hex(buffer, requested) {
    if (buffer.isNull() || requested === 0) return '';
    try {
        const length = Math.min(requested, 256);
        const bytes = new Uint8Array(buffer.readByteArray(length));
        const text = [];
        for (let index = 0; index < length; ++index) {
            text.push(bytes[index].toString(16).padStart(2, '0'));
        }
        return text.join(' ');
    } catch (error) {
        return 'ERR:' + error;
    }
}

function objectName(attributes) {
    if (attributes.isNull()) return null;
    try {
        const unicode = attributes.add(16).readPointer();
        if (unicode.isNull()) return null;
        const length = unicode.readU16();
        const buffer = unicode.add(8).readPointer();
        if (buffer.isNull() || length === 0 || length > 4096) return null;
        return buffer.readUtf16String(length / 2);
    } catch (_) {
        return null;
    }
}

function watchOpen(exportName) {
    const address = ntdll.getExportByName(exportName);
    Interceptor.attach(address, {
        onEnter(args) {
            this.output = args[0];
            this.name = objectName(args[2]);
        },
        onLeave(result) {
            try {
                if (result.toInt32() !== 0 || !this.name || !interesting.test(this.name)) return;
                const key = this.output.readPointer().toString();
                if (watched.has(key)) return;
                watched.set(key, this.name);
                send({ event: 'handle_watch', name: this.name, handle: key });
            } catch (_) {
                // Observation failures must not disturb the vendor call.
            }
        },
    });
}

try {
    watchOpen('NtOpenFile');
    watchOpen('NtCreateFile');
} catch (error) {
    send({ event: 'hook_error', hook: 'open', error: String(error) });
}

try {
    const address = ntdll.getExportByName('NtDeviceIoControlFile');
    Interceptor.attach(address, {
        onEnter(args) {
            try {
                const key = args[0].toString();
                if (!watched.has(key)) return;
                this.id = ++sequence;
                this.name = watched.get(key);
                this.code = args[5].toUInt32();
                this.inputSize = args[7].toUInt32();
                this.outputSize = args[9].toUInt32();
                this.output = args[8];
                this.outputLength = args[9];
                send({
                    event: 'ioctl_call',
                    id: this.id,
                    name: this.name,
                    code: '0x' + this.code.toString(16).padStart(8, '0'),
                    inputSize: this.inputSize,
                    input: hex(args[6], this.inputSize),
                });
            } catch (_) {}
        },
        onLeave(result) {
            if (this.id === undefined) return;
            try {
                send({
                    event: 'ioctl_result',
                    id: this.id,
                    name: this.name,
                    code: '0x' + this.code.toString(16).padStart(8, '0'),
                    status: '0x' + (result.toInt32() >>> 0).toString(16),
                    output: hex(this.output, this.outputSize),
                });
            } catch (_) {}
        },
    });
} catch (error) {
    send({ event: 'hook_error', hook: 'NtDeviceIoControlFile', error: String(error) });
}

// Some vendor code calls the Win32 wrapper instead of ntdll.
try {
    const address = kernel32.getExportByName('DeviceIoControl');
    Interceptor.attach(address, {
        onEnter(args) {
            try {
                const key = args[0].toString();
                if (!watched.has(key)) return;
                this.id = ++sequence;
                this.name = watched.get(key);
                this.code = args[1].toUInt32();
                this.inputSize = args[3].toUInt32();
                this.outputSize = args[5].toUInt32();
                this.output = args[4];
                send({
                    event: 'win32_ioctl_call',
                    id: this.id,
                    name: this.name,
                    code: '0x' + this.code.toString(16).padStart(8, '0'),
                    inputSize: this.inputSize,
                    input: hex(args[2], this.inputSize),
                });
            } catch (_) {}
        },
        onLeave(result) {
            if (this.id === undefined) return;
            try {
                send({
                    event: 'win32_ioctl_result',
                    id: this.id,
                    name: this.name,
                    code: '0x' + this.code.toString(16).padStart(8, '0'),
                    status: 'ok=' + (result.toInt32() !== 0),
                    output: hex(this.output, this.outputSize),
                });
            } catch (_) {}
        },
    });
} catch (error) {
    send({ event: 'hook_error', hook: 'DeviceIoControl', error: String(error) });
}

send({
    event: 'io_ready',
    pid: Process.id,
    module: Process.mainModule ? Process.mainModule.name : '',
});
