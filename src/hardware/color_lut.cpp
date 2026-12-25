#include "hardware/color_lut.hpp"
#include "hardware/honor_wmi.hpp"

#include <windows.h>
#include <icm.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <optional>
#include <vector>

namespace honor {
namespace {

// The CONFIG layouts follow the 64-bit Intel driver ABI documented in the reference
// project's PixelTransformation.cs. Only the identifiable internal 17-point block is used.
constexpr int samples = 17;
constexpr std::size_t points = samples * samples * samples;
constexpr UINT invalid_data = 0x4800000F;
using Lut = std::vector<double>;

template<std::size_t Size>
struct Buffer {
    alignas(void*) std::array<std::byte, Size> data{};

    template<class T>
    void set(std::size_t offset, T value) { std::memcpy(data.data() + offset, &value, sizeof(T)); }

    UINT field(std::size_t offset) const
    {
        UINT value;
        std::memcpy(&value, data.data() + offset, sizeof(value));
        return value;
    }
};

using Block = Buffer<144>;
using Enumerate = UINT (*)(void*, UINT*, void**);
using DriverCall = UINT (*)(void*, void*);

[[noreturn]] void unsupported(const char* message)
{
    throw HardwareError(ExitCode::unsupported, message);
}

struct Library {
    HMODULE handle = LoadLibraryExW(L"ControlLib.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    ~Library() { if (handle) FreeLibrary(handle); }

    template<class Function>
    Function get(const char* name)
    {
        const auto function = handle ? GetProcAddress(handle, name) : nullptr;
        if (!function) unsupported("Intel display color transformation is unavailable");
        return std::bit_cast<Function>(function);
    }
};

std::vector<void*> enumerate(Enumerate get, void* owner)
{
    UINT count = 0;
    if (get(owner, &count, nullptr) || count == 0 || count > 64) return {};
    std::vector<void*> result(count);
    if (get(owner, &count, result.data()) || count > result.size()) return {};
    result.resize(count);
    return result;
}

struct Profile {
    HPROFILE handle;
    explicit Profile(std::wstring path)
    {
        PROFILE descriptor{PROFILE_FILENAME, path.data(),
                           static_cast<DWORD>((path.size() + 1) * sizeof(wchar_t))};
        handle = OpenColorProfileW(&descriptor, PROFILE_READ, FILE_SHARE_READ, OPEN_EXISTING);
        if (!handle) unsupported("The installed ICC display profiles could not be opened");
    }
    ~Profile() { CloseColorProfile(handle); }
};

Lut build_lut(const std::wstring& source)
{
    std::array<wchar_t, MAX_PATH> directory{};
    DWORD size = static_cast<DWORD>(directory.size());
    if (!GetColorDirectoryW(nullptr, directory.data(), &size)) {
        unsupported("Could not locate installed color profiles");
    }
    const auto path = std::wstring(directory.data()) + L"\\";
    const Profile source_profile(path + source);
    const Profile native_profile(path + L"HonorNative.icc");
    HPROFILE profiles[]{source_profile.handle, native_profile.handle};
    DWORD intents[]{INTENT_RELATIVE_COLORIMETRIC, INTENT_RELATIVE_COLORIMETRIC};
    struct Transform {
        HTRANSFORM handle;
        ~Transform() { if (handle) DeleteColorTransform(handle); }
    } transform{CreateMultiProfileTransform(profiles, 2, intents, 2, BEST_MODE, 0)};
    if (!transform.handle) unsupported("Windows cannot build a transform to HonorNative.icc");

    std::vector<COLOR> input(points), output(points);
    for (std::size_t index = 0; index < points; ++index) {
        const auto encode = [](std::size_t value) { return static_cast<WORD>(value * 65535 / (samples - 1)); };
        input[index].rgb = {encode(index / (samples * samples)),
                            encode(index / samples % samples), encode(index % samples)};
    }
    if (!TranslateColors(transform.handle, input.data(), static_cast<DWORD>(input.size()), COLOR_RGB,
                         output.data(), COLOR_RGB)) {
        unsupported("Windows cannot translate the selected display profile");
    }
    Lut result(points * 3);
    for (std::size_t i = 0; i < points; ++i) {
        result[i * 3] = output[i].rgb.red / 65535.0;
        result[i * 3 + 1] = output[i].rgb.green / 65535.0;
        result[i * 3 + 2] = output[i].rgb.blue / 65535.0;
    }
    return result;
}

bool matches(const Lut& a, const Lut& b)
{
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](double x, double y) {
        return std::abs(x - y) <= 2.0 / 1024.0 + 0.00001;
    });
}

}

struct ColorLut::Session {
    Library driver;
    UINT (*close)(void*) = driver.get<UINT (*)(void*)>("ctlClose");
    DriverCall get = driver.get<DriverCall>("ctlPixelTransformationGetConfig");
    DriverCall set = driver.get<DriverCall>("ctlPixelTransformationSetConfig");
    void* api = nullptr;
    void* display = nullptr;
    Block block;
    std::optional<Lut> original;
    std::optional<Lut> applied;
    bool changed = false;

    explicit Session(UINT internal_target)
    {
        static_assert(sizeof(void*) == 8);
        const auto init = driver.get<UINT (*)(void*, void**)>("ctlInit");
        const auto devices = driver.get<Enumerate>("ctlEnumerateDevices");
        const auto outputs = driver.get<Enumerate>("ctlEnumerateDisplayOutputs");
        const auto encoder = driver.get<DriverCall>("ctlGetAdaperDisplayEncoderProperties");
        Buffer<36> args;
        args.set(0, 36U);
        args.set(8, 0x00010000U);
        if (init(args.data.data(), &api) || !api) unsupported("Intel graphics initialization failed");
        try {
            for (auto* device : enumerate(devices, api)) {
                for (auto* output : enumerate(outputs, device)) {
                    Buffer<112> properties;
                    properties.set(0, 112U);
                    if (encoder(output, properties.data.data()) || properties.field(8) != internal_target ||
                        (properties.field(36) & 1) == 0) continue;
                    if (find_block(output)) {
                        display = output;
                        original = read();
                        return;
                    }
                }
            }
            unsupported("Internal panel has no supported Intel 3D LUT block");
        } catch (...) {
            close(api);
            throw;
        }
    }

    ~Session() { if (api) close(api); }

    bool find_block(void* output)
    {
        Buffer<272> request;
        request.set(0, 272U);
        if (get(output, request.data.data())) return false;
        const auto count = request.field(256);
        if (!count || count > 64) return false;
        std::vector<Block> blocks(count);
        for (auto& entry : blocks) entry.set(0, 144U);
        request.set(264, blocks.data());
        if (get(output, request.data.data()) || request.field(256) > count) return false;
        for (const auto& entry : blocks) {
            if (entry.field(12) == 2 && (entry.field(24) == 0 || entry.field(24) == samples)) {
                block = entry;
                return true;
            }
        }
        return false;
    }

    Block descriptor(double* values)
    {
        auto copy = block;
        copy.set(0, 144U);
        copy.set(16, 24U);
        copy.set(24, static_cast<UINT>(samples));
        copy.set(32, values);
        return copy;
    }

    std::optional<Lut> read()
    {
        Lut data(points * 3);
        auto copy = descriptor(data.data());
        Buffer<272> request;
        request.set(0, 272U);
        request.set(8, 1U);
        request.set(256, 1U);
        request.set(264, &copy);
        const auto result = get(display, request.data.data());
        if (result == invalid_data) return std::nullopt;
        if (result != 0) throw HardwareError(ExitCode::failure, "Intel color LUT read failed");
        return data;
    }

    void write(Lut* values)
    {
        auto copy = values ? descriptor(values->data()) : block;
        Buffer<32> request;
        request.set(0, 32U);
        request.set(8, values ? 2U : 1U);
        request.set(16, 1U);
        request.set(24, &copy);
        if (set(display, request.data.data()) != 0) {
            throw HardwareError(ExitCode::failure, "Intel driver rejected the color LUT");
        }
    }
};

ColorLut::ColorLut(std::uint32_t internal_target) : session_(std::make_unique<Session>(internal_target)) {}
ColorLut::~ColorLut() = default;

void ColorLut::apply(const std::wstring& source_profile)
{
    if (!session_->changed) session_->original = session_->read();
    auto values = source_profile == L"HonorNative.icc" ? std::nullopt :
                  std::optional{build_lut(source_profile)};
    auto previous = session_->read();
    session_->write(values ? &*values : nullptr);
    session_->changed = true;
    session_->applied = std::move(values);
    try {
        const auto readback = session_->read();
        if (session_->applied && (!readback || !matches(*session_->applied, *readback))) {
            throw HardwareError(ExitCode::write_unconfirmed, "Intel color LUT readback differs from the request");
        }
        session_->applied = readback;
    } catch (const HardwareError&) {
        try {
            session_->write(previous ? &*previous : nullptr);
            session_->applied = std::move(previous);
        } catch (const HardwareError&) {
            throw HardwareError(ExitCode::write_unconfirmed, "LUT readback failed and the previous LUT could not be restored");
        }
        throw;
    }
}

void ColorLut::restore()
{
    if (!session_->changed) return;
    const auto current = session_->read();
    if ((!session_->applied && !current) ||
        (session_->applied && current && matches(*session_->applied, *current))) {
        session_->write(session_->original ? &*session_->original : nullptr);
    }
    session_->changed = false;
}

std::optional<bool> ColorLut::matches_applied()
{
    if (!session_->changed) return std::nullopt;
    try {
        const auto current = session_->read();
        if (session_->applied) {
            return current && matches(*session_->applied, *current);
        }
        return !current.has_value();
    } catch (const HardwareError&) {
        return std::nullopt;
    }
}

}
