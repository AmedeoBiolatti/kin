#pragma once

#include <algorithm>
#include <memory>
#include <mutex>
#include <span>
#include <utility>

extern "C" int kin_inflate_shader(unsigned char* output, int capacity, const unsigned char* input, int length);

namespace kin::gpu {

// The generated table lives for the process. Pipeline workers can request the
// same shader concurrently, and GpuShader retains the span for later variants.
struct CompressedShader {
    std::span<const unsigned char> stream;
    int size;
    mutable std::once_flag once{};
    mutable std::unique_ptr<unsigned char[]> decoded{};

    std::span<const unsigned char> get() const {
        std::call_once(once, [this] {
            constexpr int header = 20;
            if (size < header || size % 4)
                return;
            auto packed = std::make_unique_for_overwrite<unsigned char[]>(static_cast<std::size_t>(size));
            if (kin_inflate_shader(packed.get(), size, stream.data(), static_cast<int>(stream.size())) != size)
                return;

            // Undo kin_pack_shaders.py. Restore the instruction headers first:
            // their word counts locate the operands in the remaining three passes.
            auto bytes = std::make_unique_for_overwrite<unsigned char[]>(static_cast<std::size_t>(size));
            std::copy_n(packed.get(), header, bytes.get());
            const int words = (size - header) / 4;
            int next = 0;
            const auto restore = [&](int offset) {
                for (int i = 0; i < 4; ++i)
                    bytes[offset + i] = packed[header + i * words + next];
                ++next;
            };
            for (int column = 0; column < 4; ++column) {
                for (int at = header; at < size;) {
                    if (column == 0)
                        restore(at);
                    const int count = bytes[at + 2] | (bytes[at + 3] << 8);
                    if (!count || count > (size - at) / 4)
                        return;
                    if (column > 0) {
                        const int stop = column == 3 ? count : std::min(count, column + 1);
                        for (int operand = column; operand < stop; ++operand)
                            restore(at + 4 * operand);
                    }
                    at += count * 4;
                }
            }
            decoded = std::move(bytes);
        });
        if (!decoded)
            return {};
        return {decoded.get(), static_cast<std::size_t>(size)};
    }
};

} // namespace kin::gpu
