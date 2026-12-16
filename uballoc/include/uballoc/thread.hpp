// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <atomic>
#include <optional>
#include <array>
#include <cassert>
#include <functional>

#include "packed.hpp"

namespace uballoc {

// 8 → 32 for multi-process co-location (AR-29), 32 → 128, then → 256 for
// several containers per node on an 8-node cluster. The VA reservation is
// not grown: each process gets 128 GB per bracket instead of 1 TB
// (MAX_SEGMENTS is 1024 instead of 8192). Mixing processes built for
// different values is rejected through LAYOUT_VERSION.
constexpr size_t MAX_PROCESSES = 256;
// Thread slots per process. Thread ids are 16-bit and are not reused while
// a process lives, so MAX_NUM_CORES * MAX_PROCESSES must fit in 16 bits:
// 256 processes leave 255 threads per process (384 before). A thread
// beyond that limit stops the process with an error message.
constexpr size_t MAX_NUM_CORES = 255;
constexpr size_t COUNT_THREAD = MAX_NUM_CORES * MAX_PROCESSES;
static_assert(COUNT_THREAD >= MAX_PROCESSES * MAX_NUM_CORES,
              "COUNT_THREAD must accommodate MAX_PROCESSES * MAX_NUM_CORES threads");
static_assert(COUNT_THREAD <= 65535, "thread ids are 16-bit (ThreadId stores id + 1)");

class ThreadId {
public:
    using StorageType = uint16_t;
    
private:
    StorageType id_;  // Store id + 1 internally for nonzero optimization
    
public:
    constexpr ThreadId() : id_(1) {}  // Default to 0 (stored as 1)
    
    constexpr explicit ThreadId(uint16_t id) : id_(id + 1) {
        // Runtime check that survives release builds (assert is compiled
        // out under -DNDEBUG). __builtin_trap is constexpr-compatible
        // and aborts immediately, preventing silent OOB writes to
        // small_owned_[tid] etc. (PR #23 review P2)
        if (id >= COUNT_THREAD) __builtin_trap();
    }
    
    constexpr uint16_t get() const { return id_ - 1; }
    constexpr StorageType internal() const { return id_; }
    
    constexpr operator uint16_t() const { return get(); }
    
    constexpr bool operator==(const ThreadId& other) const { return id_ == other.id_; }
    constexpr bool operator!=(const ThreadId& other) const { return id_ != other.id_; }
    
    static constexpr ThreadId invalid() { return ThreadId(); }
};

template<typename T>
class ThreadArray {
public:
    static constexpr size_t SIZE = COUNT_THREAD + 1;
    
private:
    std::array<T, SIZE> data_{};
    
public:
    ThreadArray() = default;
    
    T& operator[](ThreadId id) {
        return data_[id.internal()];
    }
    
    const T& operator[](ThreadId id) const {
        return data_[id.internal()];
    }
    
    class Iterator {
        ThreadArray* arr_;
        size_t idx_;
    public:
        Iterator(ThreadArray* arr, size_t idx) : arr_(arr), idx_(idx) {}
        T& operator*() { return arr_->data_[idx_]; }
        Iterator& operator++() { idx_++; return *this; }
        bool operator!=(const Iterator& other) const { return idx_ != other.idx_; }
    };
    
    Iterator begin() { return Iterator(this, 1); }
    Iterator end() { return Iterator(this, SIZE); }
    
    size_t size() const { return COUNT_THREAD; }
};

}