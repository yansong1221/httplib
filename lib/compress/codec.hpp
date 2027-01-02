#pragma once
#include "compress/compressor.hpp"
#include "httplib/forward.hpp"
#include <algorithm>
#include <boost/system/error_code.hpp>
#include <cstddef>
#include <cstring>
#include <memory>
#include <new>
#include <utility>
#include <vector>

// 压缩层内部接缝：只被 lib/compress/*.cpp 引用，不进入公共头与 body_writer.hpp
// 的包含链，因此 zlib / zstd / Brotli 的 C 头与返回码映射都留在各自后端 TU。
namespace httplib::compress::detail
{
    /** 压缩产物缓冲：跨流保留容量，reset 时只清 size。 */
    struct buffer_storage
    {
        std::vector<char> data;
        std::size_t size = 0;

        buffer_storage() { data.reserve(16384); }

        char*
        writable()
        {
            if (size == data.size())
            {
                grow(std::max<std::size_t>(4096, data.size() * 2));
            }
            return data.data() + size;
        }

        std::size_t
        spare() const noexcept
        {
            return data.size() - size;
        }

        void
        ensure(std::size_t extra)
        {
            if (extra > data.size() - size)
            {
                grow(std::max(size + extra, std::max<std::size_t>(4096, data.size() * 2)));
            }
        }

        void
        commit(std::size_t n) noexcept
        {
            size += n;
        }

        net::const_buffer
        buffer() const noexcept
        {
            return net::buffer(data.data(), size);
        }

        void
        clear() noexcept
        {
            size = 0;
        }

        void
        consume(std::size_t bytes)
        {
            if (bytes >= size)
            {
                size = 0;
                return;
            }
            std::memmove(data.data(), data.data() + bytes, size - bytes);
            size -= bytes;
        }

      private:
        void
        grow(std::size_t target)
        {
            data.resize(target);
        }
    };

    /** 后端对象的内联构造槽位：零额外堆分配，各后端由 construct_in<T> 静态校验容量/对齐。 */
    struct codec_slot
    {
        alignas(64) std::byte storage[192];
        bool constructed = false;
    };

    template <typename T, typename... Args>
    T&
    construct_in(codec_slot& slot, Args&&... args)
    {
        static_assert(sizeof(T) <= sizeof(slot.storage));
        static_assert(alignof(T) <= alignof(codec_slot));
        if (!slot.constructed)
        {
            std::construct_at(reinterpret_cast<T*>(slot.storage), std::forward<Args>(args)...);
            slot.constructed = true;
        }
        return *std::launder(reinterpret_cast<T*>(slot.storage));
    }

    template <typename T>
    T&
    state_in(codec_slot& slot) noexcept
    {
        return *std::launder(reinterpret_cast<T*>(slot.storage));
    }

    template <typename T>
    void
    destroy_in(codec_slot& slot) noexcept
    {
        if (slot.constructed)
        {
            state_in<T>(slot).~T();
            slot.constructed = false;
        }
    }

    /** 后端操作表：每个后端 TU 只导出一个实例，compressor.cpp 由单一清单集中登记。 */
    struct codec_ops
    {
        void (*init)(codec_slot&, buffer_storage&, compressor::mode, boost::system::error_code&);
        void (*write)(codec_slot&, net::const_buffer const&, bool more, boost::system::error_code&);
        void (*finish)(codec_slot&, boost::system::error_code&);
        void (*destroy)(codec_slot&) noexcept;
    };

    /** 从遵循统一接口的后端类生成 ops；后端类需提供 T(buffer_storage&)、init/write/finish。 */
    template <typename T>
    constexpr codec_ops
    codec_ops_for() noexcept
    {
        return {
            [](codec_slot& slot, buffer_storage& buf, compressor::mode m, boost::system::error_code& ec)
            { construct_in<T>(slot, buf).init(m, ec); },
            [](codec_slot& slot, net::const_buffer const& in, bool more, boost::system::error_code& ec)
            { state_in<T>(slot).write(in, more, ec); },
            [](codec_slot& slot, boost::system::error_code& ec) { state_in<T>(slot).finish(ec); },
            [](codec_slot& slot) noexcept { destroy_in<T>(slot); },
        };
    }

    // 只声明已启用后端的 ops；清单与 compressor.cpp 的注册表同源。
#define HTTPLIB_COMPRESS_CODEC(name, ops) extern codec_ops const ops;
#include "compress/codec_list.hpp"
#undef HTTPLIB_COMPRESS_CODEC
} // namespace httplib::compress::detail
