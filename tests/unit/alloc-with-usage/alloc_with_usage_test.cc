/*
 * Copyright (C) 2026 WAMR Community.  All rights reserved.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
 */

#include "test_helper.h"
#include "gtest/gtest.h"
#include "wasm_export.h"

#include <sys/mman.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>
#include <unordered_map>
#include <vector>

#ifndef ALLOC_WITH_USAGE_FIXTURE_EXT
#define ALLOC_WITH_USAGE_FIXTURE_EXT ".wasm"
#endif

namespace {

constexpr size_t wasm_page_size = 64 * 1024;

struct AllocatorState {
    uint32_t linear_malloc_calls = 0;
    uint32_t linear_realloc_calls = 0;
    uint32_t linear_free_calls = 0;
    size_t last_linear_malloc_size = 0;
    size_t last_linear_realloc_size = 0;
    std::unordered_map<void *, size_t> linear_blocks;
};

AllocatorState g_state;

/*
 * Reserve the full [base, base + map_len) virtual range with PROT_NONE so
 * WAMR's memory_data_end pointer arithmetic stays valid without committing
 * 4 GiB of physical RAM, then enable read/write on the boundary Wasm pages
 * exercised by the tests.
 */
void *
map_linear_block(size_t size)
{
    size_t map_len = size == 0 ? wasm_page_size : size;
    auto *base = static_cast<uint8_t *>(
        mmap(nullptr, map_len, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
    if (base == MAP_FAILED)
        return nullptr;

    if (map_len <= 2 * wasm_page_size) {
        if (mprotect(base, map_len, PROT_READ | PROT_WRITE) != 0) {
            munmap(base, map_len);
            return nullptr;
        }
    }
    else {
        if (mprotect(base, wasm_page_size, PROT_READ | PROT_WRITE) != 0
            || mprotect(base + map_len - wasm_page_size, wasm_page_size,
                        PROT_READ | PROT_WRITE)
                   != 0) {
            munmap(base, map_len);
            return nullptr;
        }
    }

    g_state.linear_blocks[base] = map_len;
    return base;
}

void *
usage_malloc(mem_alloc_usage_t usage, size_t size)
{
    if (usage == Alloc_For_LinearMemory) {
        g_state.linear_malloc_calls++;
        g_state.last_linear_malloc_size = size;
        return map_linear_block(size);
    }
    return malloc(size == 0 ? 1 : size);
}

void *
usage_realloc(mem_alloc_usage_t usage, bool full_size_mmaped, void *ptr,
              size_t size)
{
    (void)full_size_mmaped;
    if (usage != Alloc_For_LinearMemory)
        return realloc(ptr, size == 0 ? 1 : size);

    g_state.linear_realloc_calls++;
    g_state.last_linear_realloc_size = size;
    if (!ptr)
        return map_linear_block(size);

    auto it = g_state.linear_blocks.find(ptr);
    if (it == g_state.linear_blocks.end())
        return nullptr;

    size_t old_len = it->second;
    void *new_base = map_linear_block(size);
    if (!new_base)
        return nullptr;

    size_t new_len = size == 0 ? wasm_page_size : size;
    size_t copy_head =
        (old_len <= 2 * wasm_page_size && new_len <= 2 * wasm_page_size)
            ? std::min(old_len, new_len)
            : wasm_page_size;
    memcpy(new_base, ptr, copy_head);

    munmap(ptr, old_len);
    g_state.linear_blocks.erase(ptr);
    return new_base;
}

void
usage_free(mem_alloc_usage_t usage, void *ptr)
{
    if (!ptr)
        return;
    if (usage == Alloc_For_LinearMemory) {
        g_state.linear_free_calls++;
        auto it = g_state.linear_blocks.find(ptr);
        if (it != g_state.linear_blocks.end()) {
            munmap(ptr, it->second);
            g_state.linear_blocks.erase(it);
        }
        return;
    }
    free(ptr);
}

struct Guest {
    explicit Guest(const std::string &name)
    {
        std::ifstream file(get_test_binary_dir() + "/" + name
                               + ALLOC_WITH_USAGE_FIXTURE_EXT,
                           std::ios::binary);
        binary.assign(std::istreambuf_iterator<char>(file),
                      std::istreambuf_iterator<char>());
        module = wasm_runtime_load(binary.data(),
                                   static_cast<uint32_t>(binary.size()), error,
                                   sizeof(error));
    }

    ~Guest()
    {
        if (exec_env)
            wasm_runtime_destroy_exec_env(exec_env);
        if (instance)
            wasm_runtime_deinstantiate(instance);
        if (module)
            wasm_runtime_unload(module);
    }

    bool instantiate()
    {
        if (!module)
            return false;
        instance =
            wasm_runtime_instantiate(module, 8192, 0, error, sizeof(error));
        if (!instance)
            return false;
        exec_env = wasm_runtime_create_exec_env(instance, 8192);
        return exec_env != nullptr;
    }

    bool call(const char *name, std::initializer_list<uint32_t> args,
              uint32_t *result = nullptr)
    {
        auto *func = wasm_runtime_lookup_function(instance, name);
        if (!func)
            return false;
        uint32_t argv[4] = {};
        std::copy(args.begin(), args.end(), argv);
        if (!wasm_runtime_call_wasm(exec_env, func,
                                    static_cast<uint32_t>(args.size()), argv))
            return false;
        if (result)
            *result = argv[0];
        return true;
    }

    std::vector<uint8_t> binary;
    char error[128] = {};
    wasm_module_t module = nullptr;
    wasm_module_inst_t instance = nullptr;
    wasm_exec_env_t exec_env = nullptr;
};

class AllocWithUsageTest : public testing::Test
{
  protected:
    void SetUp() override
    {
        g_state = AllocatorState();

        RuntimeInitArgs init_args = {};
        init_args.mem_alloc_type = Alloc_With_Allocator;
        init_args.mem_alloc_option.allocator.malloc_func =
            reinterpret_cast<void *>(usage_malloc);
        init_args.mem_alloc_option.allocator.realloc_func =
            reinterpret_cast<void *>(usage_realloc);
        init_args.mem_alloc_option.allocator.free_func =
            reinterpret_cast<void *>(usage_free);

        ASSERT_TRUE(wasm_runtime_full_init(&init_args));
    }

    void TearDown() override
    {
        wasm_runtime_destroy();
        EXPECT_TRUE(g_state.linear_blocks.empty());
    }
};

TEST_F(AllocWithUsageTest, instantiates_and_grows_small_memory)
{
    Guest guest("grow");
    ASSERT_TRUE(guest.instantiate()) << guest.error;
    EXPECT_EQ(1u, g_state.linear_malloc_calls);
    EXPECT_EQ(wasm_page_size, g_state.last_linear_malloc_size);

    ASSERT_TRUE(guest.call("store32", { 0, 0x12345678u }));

    uint32_t res = 0;
    ASSERT_TRUE(guest.call("grow", { 1 }, &res));
    EXPECT_EQ(1u, res);
    EXPECT_EQ(1u, g_state.linear_realloc_calls);
    EXPECT_EQ(2 * wasm_page_size, g_state.last_linear_realloc_size);

    ASSERT_TRUE(guest.call("store32", { wasm_page_size, 0x9abcdef0u }));
    ASSERT_TRUE(guest.call("load32", { 0 }, &res));
    EXPECT_EQ(0x12345678u, res);
    ASSERT_TRUE(guest.call("load32", { wasm_page_size }, &res));
    EXPECT_EQ(0x9abcdef0u, res);
}

TEST_F(AllocWithUsageTest, four_gib_initial_memory)
{
    Guest guest("initial_four_gib");
#if SIZE_MAX >= 0x100000000ULL
    constexpr size_t four_gib = static_cast<size_t>(0x100000000ULL);
    constexpr uint32_t tail_word_offset = 0xfffffffcu;

    ASSERT_TRUE(guest.instantiate()) << guest.error;
    EXPECT_EQ(1u, g_state.linear_malloc_calls);
    EXPECT_EQ(four_gib, g_state.last_linear_malloc_size);

    uint32_t res = 0;
    ASSERT_TRUE(guest.call("store32", { tail_word_offset, 0xdeadbeefu }));
    ASSERT_TRUE(guest.call("load32", { tail_word_offset }, &res));
    EXPECT_EQ(0xdeadbeefu, res);
    EXPECT_FALSE(guest.call("load32", { tail_word_offset + 1 }));
    wasm_runtime_clear_exception(guest.instance);
#else
    ASSERT_NE(nullptr, guest.module) << guest.error;
    EXPECT_FALSE(guest.instantiate());
    EXPECT_NE(std::string::npos,
              std::string(guest.error).find("allocate linear memory failed"))
        << guest.error;
    EXPECT_EQ(0u, g_state.linear_malloc_calls);
#endif
}

TEST_F(AllocWithUsageTest, four_gib_memory_grow)
{
    Guest guest("grow");
    ASSERT_TRUE(guest.instantiate()) << guest.error;
    ASSERT_TRUE(guest.call("store32", { 0, 0x12345678u }));

    uint32_t res = 0;
    ASSERT_TRUE(guest.call("grow", { 65535 }, &res));
#if SIZE_MAX >= 0x100000000ULL
    constexpr size_t four_gib = static_cast<size_t>(0x100000000ULL);
    constexpr uint32_t tail_word_offset = 0xfffffffcu;

    EXPECT_EQ(1u, res);
    EXPECT_EQ(1u, g_state.linear_realloc_calls);
    EXPECT_EQ(four_gib, g_state.last_linear_realloc_size);

    ASSERT_TRUE(guest.call("load32", { 0 }, &res));
    EXPECT_EQ(0x12345678u, res);
    ASSERT_TRUE(guest.call("store32", { tail_word_offset, 0xcafebabeu }));
    ASSERT_TRUE(guest.call("load32", { tail_word_offset }, &res));
    EXPECT_EQ(0xcafebabeu, res);
    EXPECT_FALSE(guest.call("load32", { tail_word_offset + 1 }));
    wasm_runtime_clear_exception(guest.instance);
#else
    EXPECT_EQ(UINT32_MAX, res);
    EXPECT_EQ(0u, g_state.linear_realloc_calls);
    ASSERT_TRUE(guest.call("load32", { 0 }, &res));
    EXPECT_EQ(0x12345678u, res);
#endif
}

} // namespace
