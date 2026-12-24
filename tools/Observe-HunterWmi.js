'use strict';

const zero = ptr(0);
const ole = Process.getModuleByName('ole32.dll');
const oleaut = Process.getModuleByName('oleaut32.dll');
const api = (module, name, result, args) =>
    new NativeFunction(module.getExportByName(name), result, args);
const initialize = api(ole, 'CoInitializeEx', 'int', ['pointer', 'uint']);
const uninitialize = api(ole, 'CoUninitialize', 'void', []);
const parseGuid = api(ole, 'CLSIDFromString', 'int', ['pointer', 'pointer']);
const create = api(ole, 'CoCreateInstance', 'int', ['pointer', 'pointer', 'uint', 'pointer', 'pointer']);
const allocBstr = api(oleaut, 'SysAllocString', 'pointer', ['pointer']);
const freeBstr = api(oleaut, 'SysFreeString', 'void', ['pointer']);
const initVariant = api(oleaut, 'VariantInit', 'void', ['pointer']);
const clearVariant = api(oleaut, 'VariantClear', 'int', ['pointer']);
const dimensions = api(oleaut, 'SafeArrayGetDim', 'uint', ['pointer']);
const lower = api(oleaut, 'SafeArrayGetLBound', 'int', ['pointer', 'uint', 'pointer']);
const upper = api(oleaut, 'SafeArrayGetUBound', 'int', ['pointer', 'uint', 'pointer']);
const getElement = api(oleaut, 'SafeArrayGetElement', 'int', ['pointer', 'pointer', 'pointer']);
const utf16 = Memory.allocUtf16String;

const releaseSlot = 2;
const connectServerSlot = 3;
const getPropertySlot = 4;
const execMethodSlot = 24;
const getResultObjectSlot = 3;

function entry(object, slot) {
    return object.readPointer().add(slot * Process.pointerSize).readPointer();
}

function method(object, slot, result, args) {
    return new NativeFunction(entry(object, slot), result, ['pointer', ...args]);
}

function check(hr, operation) {
    if (hr < 0) throw new Error(operation + ': HRESULT 0x' + (hr >>> 0).toString(16));
}

function guid(text) {
    const result = Memory.alloc(16);
    check(parseGuid(utf16(text), result), 'Parse WMI interface identifier');
    return result;
}

function property(object, name, details) {
    if (object.isNull()) return null;
    const value = Memory.alloc(24);
    initVariant(value);
    try {
        const get = method(object, getPropertySlot, 'int', ['pointer', 'int', 'pointer', 'pointer', 'pointer']);
        const hr = get(object, utf16(name), 0, value, zero, zero);
        const type = value.readU16();
        if (details) Object.assign(details, {hr, type});
        // VT_ARRAY | VT_UI1, optionally passed by reference.
        if (hr !== 0 || (type !== 0x2011 && type !== 0x6011)) return null;
        let array = value.add(8).readPointer();
        if (type === 0x6011 && !array.isNull()) array = array.readPointer();
        const index = Memory.alloc(4);
        const last = Memory.alloc(4);
        if (array.isNull() || dimensions(array) !== 1 ||
            lower(array, 1, index) !== 0 || upper(array, 1, last) !== 0) return null;
        const first = index.readS32();
        const size = last.readS32() - first + 1;
        if (size < 0) return null;
        if (details) details.size = size;
        const item = Memory.alloc(1);
        const bytes = [];
        for (let offset = 0; offset < Math.min(size, 64); ++offset) {
            index.writeS32(first + offset);
            if (getElement(array, index, item) !== 0) return null;
            bytes.push(item.readU8().toString(16).padStart(2, '0'));
        }
        return bytes.join(' ');
    } catch (_) {
        return null;
    } finally {
        clearVariant(value);
    }
}

let sequence = 0;
const pending = new Map();
const resultHooks = new Set();

function recordResult(id, status, slot) {
    let output = null;
    const details = {};
    try {
        if (status === 0 && !slot.isNull()) {
            const object = slot.readPointer();
            details.objectAvailable = !object.isNull();
            output = property(object, 'u8Output', details);
        }
    } catch (_) {}
    send({ event: 'result', id, hr: status, output, details });
}

function observeDeferred(call, id) {
    const address = entry(call, getResultObjectSlot);
    const key = address.toString();
    if (!resultHooks.has(key)) {
        Interceptor.attach(address, {
            onEnter(args) {
                this.call = args[0].toString();
                this.id = pending.get(this.call);
                this.output = args[2];
            },
            onLeave(result) {
                const hr = result.toInt32();
                if (this.id === undefined || hr > 0) return;
                pending.delete(this.call);
                recordResult(this.id, hr, this.output);
            }
        });
        resultHooks.add(key);
    }
    if (pending.size >= 256) pending.delete(pending.keys().next().value);
    pending.set(call.toString(), id);
}

function observeExecMethod(address) {
    Interceptor.attach(address, {
        onEnter(args) {
            try {
                if (args[1].isNull() || args[2].isNull() ||
                    args[2].readUtf16String().toLowerCase() !== 'oemwmifun' ||
                    !args[1].readUtf16String().toLowerCase().includes('oemwmimethod')) return;
                this.id = ++sequence;
                this.output = args[6];
                this.call = args[7];
                this.deferred = (args[3].toInt32() & 0x10) !== 0;
                send({ event: 'call', id: this.id, input: property(args[5], 'u8Input') });
            } catch (_) {
                // An observation error must not interrupt the vendor request.
            }
        },
        onLeave(result) {
            if (this.id === undefined) return;
            const hr = result.toInt32();
            try {
                if (hr === 0 && this.deferred && !this.call.isNull()) {
                    const call = this.call.readPointer();
                    if (!call.isNull()) {
                        observeDeferred(call, this.id);
                        return;
                    }
                }
                recordResult(this.id, hr, this.output);
            } catch (_) {
                send({ event: 'result', id: this.id, hr, output: null });
            }
        }
    });
}

function install() {
    // Resolve IWbemServices with a connection. The observer issues no firmware commands.
    check(initialize(zero, 0), 'Initialize COM');
    const locator = Memory.alloc(Process.pointerSize).writePointer(zero);
    const service = Memory.alloc(Process.pointerSize).writePointer(zero);
    const scope = allocBstr(utf16('ROOT\\WMI'));
    try {
        check(create(guid('{4590F811-1D3A-11D0-891F-00AA004B2E24}'), zero, 1,
            guid('{DC12A687-737F-11CF-884D-00AA004B2E24}'), locator), 'Create WMI locator');
        const object = locator.readPointer();
        const connect = method(object, connectServerSlot, 'int',
            ['pointer', 'pointer', 'pointer', 'pointer', 'int', 'pointer', 'pointer', 'pointer']);
        check(connect(object, scope, zero, zero, zero, 0x80, zero, zero, service), 'Connect to ROOT\\WMI');
        const address = entry(service.readPointer(), execMethodSlot);
        observeExecMethod(address);
        Interceptor.flush();
        const module = Process.findModuleByAddress(address);
        send({ event: 'ready', module: module ? module.name : 'unknown' });
    } finally {
        for (const slot of [service, locator]) {
            const object = slot.readPointer();
            if (!object.isNull()) method(object, releaseSlot, 'uint', [])(object);
        }
        if (!scope.isNull()) freeBstr(scope);
        uninitialize();
    }
}

try {
    install();
} catch (error) {
    send({ event: 'observer_error', error: String(error) });
}
