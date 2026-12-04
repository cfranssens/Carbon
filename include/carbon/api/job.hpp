#pragma once 

#include "carbon/platform/pageblock.hpp"
#include "carbon/world/storage.hpp"
#include <cstddef>
#include <cstdint>
#include <sys/mman.h>

namespace api {
  // So scary 
  struct Job {
    using Fn = void (*)(const Job&);  

    bool m_active;
    void* m_ctx;
    Fn m_fn;

    platform::PageBlock* m_payload;
    const size_t* m_offsets; // Meta state 
  
    void run() {m_fn(*this);}
  };

  // Single type bump allocator
  struct BumpAllocator {
    uint8_t* m_data = reinterpret_cast<uint8_t*>(mmap(nullptr, world::BLOCK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    size_t m_count = 0;
    size_t m_blockCount = 1;
    
    size_t m_cursor = 0;
  };

  // Bump allocators with reset cursors
  class FrameArena {
    public: 
      FrameArena() {}
      ~FrameArena() {}

      Job& at(size_t index, size_t thread) {
        BumpAllocator& alloc = m_jobs[thread];

        const size_t block = index >> ALLOCATOR_BLOCK_CAPACITY_SHIFT;
        const size_t shift = index & (ALLOCATOR_BLOCK_CAPACITY - 1); 

        platform::PageBlock* pb = reinterpret_cast<platform::PageBlock*>(alloc.m_data + (block * world::BLOCK_SIZE));
        return reinterpret_cast<Job*>(pb)[shift];
      }

      template <size_t Thread> size_t pushJob(Job&& job) {
        BumpAllocator& alloc = m_jobs[Thread];
        
        // Single threaded op 
        const size_t index = alloc.m_count++;

        const size_t block = index >> ALLOCATOR_BLOCK_CAPACITY_SHIFT;
        const size_t shift = index & (ALLOCATOR_BLOCK_CAPACITY - 1);

        if (block >= alloc.m_blockCount) {
          alloc.m_data = reinterpret_cast<uint8_t*>(mremap(alloc.m_data, alloc.m_blockCount * world::BLOCK_SIZE, (alloc.m_blockCount + 1) * world::BLOCK_SIZE, MREMAP_MAYMOVE));
          alloc.m_blockCount = block + 1;
        }

        platform::PageBlock* pb = reinterpret_cast<platform::PageBlock*>(alloc.m_data + (block * world::BLOCK_SIZE));
        reinterpret_cast<Job*>(pb)[shift] = job;

        return index;
      } 

    private:
      constexpr static size_t ALLOCATOR_BLOCK_CAPACITY = world::BLOCK_SIZE / sizeof(Job);
      constexpr static size_t ALLOCATOR_BLOCK_CAPACITY_SHIFT = platform::log2_constexpr(ALLOCATOR_BLOCK_CAPACITY);

      BumpAllocator m_jobs[world::THREAD_COUNT]; // Per thread allocator. 
  };
}
