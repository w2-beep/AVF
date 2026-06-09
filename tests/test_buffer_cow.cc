#include <cstring>

#include <gtest/gtest.h>

#include "avf/core/allocator.h"
#include "avf/core/buffer.h"

namespace {

void fill_buffer(const avf::BufferPtr& buf, uint8_t value) {
    ASSERT_EQ(buf->memory_count(), 1u);
    avf::MapInfo info{};
    ASSERT_TRUE(const_cast<avf::Memory*>(buf->memory_at(0).get())->map(avf::MapMode::Write, &info));
    std::memset(info.data, value, info.size);
    const_cast<avf::Memory*>(buf->memory_at(0).get())->unmap(&info);
}

uint8_t read_first_byte(const avf::BufferPtr& buf) {
    avf::MapInfo info{};
    EXPECT_TRUE(const_cast<avf::Memory*>(buf->memory_at(0).get())->map(avf::MapMode::Read, &info));
    const auto byte = info.size > 0 ? static_cast<const uint8_t*>(info.data)[0] : 0;
    const_cast<avf::Memory*>(buf->memory_at(0).get())->unmap(&info);
    return byte;
}

}  // namespace

TEST(Buffer, AllocatedHasOneMemoryAndCorrectSize) {
    auto buf = avf::Buffer::create_allocated(64);
    ASSERT_TRUE(buf);
    EXPECT_EQ(buf->memory_count(), 1u);
    EXPECT_EQ(buf->total_size(),   64u);
    EXPECT_EQ(buf->refcount(),     1);
}

TEST(Buffer, CopyDeepClonesBytes) {
    auto src = avf::Buffer::create_allocated(32);
    fill_buffer(src, 0xAA);

    auto dst = src->copy_deep();
    ASSERT_TRUE(dst);
    EXPECT_EQ(dst->total_size(), 32u);
    EXPECT_EQ(read_first_byte(dst), 0xAA);

    // Mutating the source must not affect the deep copy.
    fill_buffer(src, 0x55);
    EXPECT_EQ(read_first_byte(src), 0x55);
    EXPECT_EQ(read_first_byte(dst), 0xAA);
}

TEST(Buffer, MakeWritableIsNoOpWhenUnique) {
    auto src           = avf::Buffer::create_allocated(16);
    auto* original_ptr = src.get();
    avf::Buffer::make_writable(src);
    EXPECT_EQ(src.get(), original_ptr);
    EXPECT_EQ(src->refcount(), 1);
}

TEST(Buffer, MakeWritableForksWhenShared) {
    auto buf1 = avf::Buffer::create_allocated(16);
    fill_buffer(buf1, 0x11);

    auto  buf2     = buf1;
    auto* original = buf1.get();
    EXPECT_EQ(buf1->refcount(), 2);
    EXPECT_FALSE(buf1->is_writable());

    avf::Buffer::make_writable(buf1);
    ASSERT_TRUE(buf1);
    EXPECT_NE(buf1.get(), buf2.get());
    EXPECT_NE(buf1.get(), original);
    EXPECT_EQ(buf1->refcount(), 1);
    EXPECT_EQ(buf2->refcount(), 1);
    EXPECT_EQ(read_first_byte(buf1), 0x11);

    fill_buffer(buf1, 0x22);
    EXPECT_EQ(read_first_byte(buf1), 0x22);
    EXPECT_EQ(read_first_byte(buf2), 0x11);
}

TEST(Buffer, PreservesTimingFieldsOnDeepCopy) {
    auto src = avf::Buffer::create_allocated(8);
    src->pts      = avf::ClockTime::from_milliseconds(123);
    src->dts      = avf::ClockTime::from_milliseconds(122);
    src->duration = avf::ClockTime::from_milliseconds(33);
    src->offset   = 42;
    src->flags    = static_cast<uint32_t>(avf::BufferFlag::KeyUnit);

    auto dst = src->copy_deep();
    ASSERT_TRUE(dst);
    EXPECT_EQ(dst->pts,      src->pts);
    EXPECT_EQ(dst->dts,      src->dts);
    EXPECT_EQ(dst->duration, src->duration);
    EXPECT_EQ(dst->offset,   42);
    EXPECT_EQ(dst->flags,    static_cast<uint32_t>(avf::BufferFlag::KeyUnit));
}
