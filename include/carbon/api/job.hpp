#pragma once 

#include "carbon/platform/allocator.hpp"
#include "carbon/platform/pageblock.hpp"
#include "carbon/world/storage.hpp"
#include <cstddef>
#include <cstdint>
#include <sys/mman.h>

namespace api {
  template <size_t... Is> struct indices {};
  template <size_t N, size_t... Is>
  struct make_indices : make_indices<N - 1, N - 1, Is...> {};
  template <size_t... Is>
  struct make_indices<0, Is...> { typedef indices<Is...> type; };

  #define QUERY_CAP 64
  constexpr static size_t QUERY_WORDS = QUERY_CAP >> platform::WORD_SHIFT;

  struct Layer {
    world::ConflictSig m_sig; 
    size_t m_queries[QUERY_WORDS];
    bool m_cached; 
  };  

  // So scary
  struct alignas(64) Job {
    typedef void (*Fn)(const Job&);

    size_t m_query; // Matched query
    void* m_ctx = nullptr;
    Fn m_fn = nullptr;
    platform::PageBlock* m_payload = nullptr;
    const size_t* m_offsets = nullptr;

    Job() = default;

    // List = typename Query::queries (lambda order, matches offsets[])
    template <typename List, typename F>
    static Job make(const F& f, size_t qIndex, const size_t* offsets, platform::PageBlock* payload) {
      Job j;
      j.m_query = qIndex;
      j.m_ctx     = const_cast<F*>(&f);
      j.m_fn      = &thunk<F, List>;
      j.m_payload = payload;
      j.m_offsets = offsets;
      return j;
    }

    void run() { m_fn(*this); }

  private:
    template <typename F, typename List>
    static void thunk(const Job& j) {
      unpack<F>(j, List());
    }

    template <typename F, typename... Ts>
    static void unpack(const Job& j, meta::type_list<Ts...> l) {
      call<F>(j, l, typename make_indices<sizeof...(Ts)>::type());
    }

    template <typename F, typename... Ts, size_t... Is>
    static void call(const Job& j, meta::type_list<Ts...>, indices<Is...>) {
      const F& f = *static_cast<const F*>(j.m_ctx);
      uint8_t* base = reinterpret_cast<uint8_t*>(j.m_payload->data());
      //std::cout << j.m_payload->m_words << std::endl;
      iterate(f, reinterpret_cast<const size_t*>(base), j.m_payload->m_words, reinterpret_cast<Ts*>(base + j.m_offsets[Is])...);
    }

    template <typename F, typename... Cols> static void iterate(const F& f, const size_t* live, size_t words, Cols* __restrict... cols) {
      for (size_t w = 0; w < words; ++w) {
        size_t bits = live[w];
        const size_t base = w << platform::WORD_SHIFT;
        if (bits == ~size_t(0)) {
          for (size_t j = 0; j < 64; ++j) f(cols[base + j]...);   // vectorizable
        } else {
          while (bits) {
            const size_t i = base + static_cast<size_t>(__builtin_ctzll(bits));
            bits &= bits - 1;
            f(cols[i]...);
          }
        }
      }
    }
  };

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

      size_t count(size_t thread) {return m_jobs[thread].m_count;}

      Job& at(size_t index, size_t thread) {
        BumpAllocator& alloc = m_jobs[thread];

        const size_t block = index >> ALLOCATOR_BLOCK_CAPACITY_SHIFT;
        const size_t shift = index & (ALLOCATOR_BLOCK_CAPACITY - 1); 

        platform::PageBlock* pb = reinterpret_cast<platform::PageBlock*>(alloc.m_data + (block * world::BLOCK_SIZE));
        return reinterpret_cast<Job*>(pb)[shift];
      }

      size_t pushJob(size_t thread, Job&& job) {
        BumpAllocator& alloc = m_jobs[thread];
        // std::cout << "New job!" << std::endl;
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

        return index; // per thread
      } 

    private:
      constexpr static size_t ALLOCATOR_BLOCK_CAPACITY = world::BLOCK_SIZE / sizeof(Job);
      constexpr static size_t ALLOCATOR_BLOCK_CAPACITY_SHIFT = platform::log2_constexpr(ALLOCATOR_BLOCK_CAPACITY);

      BumpAllocator m_jobs[world::THREAD_COUNT]; // Per thread allocator. 
  };
}
