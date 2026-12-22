#include "util/rtmemory.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <string>
#include <utility>

#include "util/messagepipe.h"
#include "util/samplebuffer.h"

#ifdef __LINUX__
#include <sys/mman.h>
#include <unistd.h>
#endif

TEST(RtMemoryTest, EmptyRangesAreIgnored) {
    mixxx::prefaultNewMemory(nullptr, 0);
    mixxx::prefaultNewMemory(nullptr, 4096);
    unsigned char value = 0xa5;
    mixxx::prefaultNewMemory(&value, 0);
    EXPECT_EQ(value, 0xa5);
}

TEST(RtMemoryTest, DoesNotWriteOutsideAnUnalignedRange) {
    std::array<unsigned char, 17> storage;
    storage.fill(0xa5);
    mixxx::prefaultNewMemory(storage.data() + 1, storage.size() - 2);
    EXPECT_EQ(storage.front(), 0xa5);
    EXPECT_EQ(storage.back(), 0xa5);
    EXPECT_EQ(storage[1], 0);
}

TEST(RtMemoryTest, PrefaultedSampleBuffersHandleEmptySizes) {
    for (SINT size : {SINT(-1), SINT(0)}) {
        mixxx::SampleBuffer buffer(size, mixxx::SampleBuffer::AllocationMode::Prefaulted);
        EXPECT_EQ(buffer.data(), nullptr);
        EXPECT_EQ(buffer.size(), 0);
        EXPECT_EQ(SampleUtil::allocPrefaulted(size), nullptr);
    }
}

TEST(RtMemoryTest, PrefaultedSampleBuffersRetainAlignmentAndOwnership) {
    mixxx::SampleBuffer buffer(16385, mixxx::SampleBuffer::AllocationMode::Prefaulted);
    ASSERT_NE(buffer.data(), nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(buffer.data()) % 16, 0);
    buffer.fill(0.25f);
    const auto* allocation = buffer.data();
    mixxx::SampleBuffer moved(std::move(buffer));
    EXPECT_EQ(buffer.data(), nullptr);
    EXPECT_EQ(buffer.size(), 0);
    EXPECT_EQ(moved.data(), allocation);
    EXPECT_EQ(moved.size(), 16385);
    for (CSAMPLE sample : moved.span()) {
        EXPECT_FLOAT_EQ(sample, 0.25f);
    }
}

TEST(RtMemoryTest, AllocatorPreservesOveralignmentAndDoesNotConstructObjects) {
    struct alignas(128) Message {
        explicit Message(int input)
                : value(input) {
        }
        int value;
    };
    mixxx::PrefaultingAllocator<Message> allocator;
    Message* data = allocator.allocate(1);
    ASSERT_NE(data, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(data) % alignof(Message), 0);
    std::construct_at(data, 42);
    EXPECT_EQ(data->value, 42);
    std::destroy_at(data);
    allocator.deallocate(data, 1);
}

TEST(RtMemoryTest, MessagePipesStartEmptyAndPreserveMessagesAcrossWraparound) {
    auto [sender, receiver] = makeTwoWayMessagePipe<int, std::string>(3, 5);
    EXPECT_EQ(sender.messageCount(), 0);
    EXPECT_EQ(receiver.messageCount(), 0);
    int request = -1;
    std::string response;
    EXPECT_FALSE(receiver.readMessage(&request));
    EXPECT_FALSE(sender.readMessage(&response));

    for (int round = 0; round < 8; ++round) {
        for (int i = 0; i < 5; ++i) {
            ASSERT_TRUE(sender.writeMessage(round * 5 + i));
        }
        EXPECT_FALSE(sender.writeMessage(-1));
        for (int i = 0; i < 5; ++i) {
            ASSERT_TRUE(receiver.readMessage(&request));
            EXPECT_EQ(request, round * 5 + i);
        }
        EXPECT_FALSE(receiver.readMessage(&request));
        for (int i = 0; i < 3; ++i) {
            ASSERT_TRUE(receiver.writeMessage(std::to_string(round * 3 + i)));
        }
        EXPECT_FALSE(receiver.writeMessage("full"));
        for (int i = 0; i < 3; ++i) {
            ASSERT_TRUE(sender.readMessage(&response));
            EXPECT_EQ(response, std::to_string(round * 3 + i));
        }
        EXPECT_FALSE(sender.readMessage(&response));
    }
}

#ifdef __LINUX__
TEST(RtMemoryTest, PrefaultsEveryIntersectingPageWithoutTouchingGuards) {
    const long pageSizeResult = sysconf(_SC_PAGESIZE);
    ASSERT_GT(pageSizeResult, 0);
    const auto pageSize = static_cast<std::size_t>(pageSizeResult);
    const auto mappedSize = 5 * pageSize;
    const std::array<std::pair<std::size_t, std::size_t>, 4> ranges{{
            {pageSize - 1, 2},
            {pageSize - 1, pageSize + 2},
            {0, 3 * pageSize},
            {3 * pageSize - 1, 1},
    }};
    for (const auto& [offset, size] : ranges) {
        SCOPED_TRACE(offset);
        SCOPED_TRACE(size);
        void* data = mmap(nullptr, mappedSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        ASSERT_NE(data, MAP_FAILED);
        const auto unmap = [mappedSize](void* address) {
            EXPECT_EQ(munmap(address, mappedSize), 0);
        };
        std::unique_ptr<void, decltype(unmap)> mapping(data, unmap);
        auto* writable = static_cast<unsigned char*>(data) + pageSize;
        ASSERT_EQ(mprotect(writable, 3 * pageSize, PROT_READ | PROT_WRITE), 0);
        ASSERT_EQ(madvise(writable, 3 * pageSize, MADV_NOHUGEPAGE), 0);
        mixxx::prefaultNewMemory(writable + offset, size);
        std::array<unsigned char, 3> residency{};
        ASSERT_EQ(mincore(writable, 3 * pageSize, residency.data()), 0);
        const auto firstPage = offset / pageSize;
        const auto lastPage = (offset + size - 1) / pageSize;
        for (std::size_t i = firstPage; i <= lastPage; ++i) {
            EXPECT_NE(residency[i] & 1, 0);
        }
    }
}
#endif
