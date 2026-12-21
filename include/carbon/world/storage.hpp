#pragma once 

#include "carbon/world/archetype.hpp"
#include <carbon/platform/allocator.hpp>

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <sys/mman.h>

namespace world {
  constexpr size_t BLOCK_SIZE = 32 * 1024; 
  constexpr size_t THREAD_COUNT = 8;
  constexpr size_t UPDATE_THREADS = 1;
  using PagedAllocator = platform::ArenaAllocator<BLOCK_SIZE>;

  struct AllocatorContext {
    PagedAllocator m_allocator; 
    const uint64_t* m_ids;   // canonical, sorted ascending
    size_t m_idCount;
    const size_t* m_offsets;
    size_t m_generation = 0;
  };
  
  // Storage object holding all Archetypes per world 
  template <typename World> class ArchetypeStorage {
    public:
      ArchetypeStorage() {
        m_storages = reinterpret_cast<uint8_t*>(mmap(nullptr, BLOCK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
      };

      struct Directory { uint8_t* m_data; size_t m_blockCount; };
    Directory m_dirs[THREAD_COUNT] = {};

    template <typename Arch> AllocatorContext* allocator(size_t thread) {
      size_t arch = world::getLocalArchetypeIndex<Arch, World>();  // below
      if (AllocatorContext* found = allocator(arch * THREAD_COUNT + thread)) return found;

      typedef typename std::aligned_storage<sizeof(AllocatorContext), alignof(AllocatorContext)>::type Storage;
      static Storage storage[THREAD_COUNT];  // zeroed, no guard
      AllocatorContext* ctx = new (static_cast<void*>(&storage[thread])) AllocatorContext;

      Directory& d = m_dirs[thread];
      const size_t block = arch >> ALLOCATOR_BLOCK_CAPACITY_SHIFT;
      if (block >= d.m_blockCount) {
        const size_t bytes = (block + 1) * BLOCK_SIZE;
        void* p = d.m_blockCount
          ? mremap(d.m_data, d.m_blockCount * BLOCK_SIZE, bytes, MREMAP_MAYMOVE)
          : mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) std::abort();
        d.m_data = static_cast<uint8_t*>(p);
        d.m_blockCount = block + 1;
      }
      reinterpret_cast<AllocatorContext**>(d.m_data)[arch] = ctx;
      return ctx;
    }

    AllocatorContext* allocator(size_t index) const {
      const Directory& d = m_dirs[index % THREAD_COUNT]; // AAAH modulo
      const size_t arch = index / THREAD_COUNT;
      if (arch >= d.m_blockCount * ALLOCATOR_BLOCK_CAPACITY) return nullptr;
      return reinterpret_cast<AllocatorContext**>(d.m_data)[arch];
    }

      size_t m_archCount = 0; 

    private: 
      uint8_t* m_storages = nullptr;
      size_t m_blockCount = 1;

      // sizeof(AllocatorContext)* == 8) 
     // ALLOCATOR_BLOCK_CAPACITY = POT when BLOCK_SIZE = POT
      constexpr static size_t ALLOCATOR_BLOCK_CAPACITY = BLOCK_SIZE / sizeof(AllocatorContext*);
      constexpr static size_t ALLOCATOR_BLOCK_CAPACITY_SHIFT = platform::log2_constexpr(ALLOCATOR_BLOCK_CAPACITY);
      static_assert(ALLOCATOR_BLOCK_CAPACITY_SHIFT > 6, "BLOCK_SIZE should be larger than one (1) PagedAllocator (64b)!");
  };
}
