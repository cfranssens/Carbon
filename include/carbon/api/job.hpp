#pragma once 

#include "carbon/platform/allocator.hpp"
#include "carbon/platform/pageblock.hpp"
#include "carbon/world/storage.hpp"
#include <cstddef>
#include <cstdint>
#include <sys/mman.h>
#include <thread>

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
    typedef void (*Fn)(const Job&, size_t);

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


    float m_dt = 0.0f;
    void run(size_t thread) { m_fn(*this, thread); }

    template <typename F, typename List>
    static void thunk(const Job& j, size_t) { unpack<F>(j, List()); }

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

    // Iterate n
    template <typename F, typename... Cols> __attribute__((always_inline)) static inline void dense(const F& f, size_t n, Cols* __restrict... cols) {
      for (size_t i = 0; i < n; ++i) f(cols[i]...);
    }

    template <typename F, typename... Cols> static void iterate(const F& f, const size_t* live, size_t words, Cols* __restrict... cols) {
      constexpr size_t WORD_BITS   = size_t(1) << platform::WORD_SHIFT;
      constexpr size_t MIN_AVG_RUN = 4; 
 
      size_t w = 0;
      while (w < words) {
        size_t bits = live[w];
        const size_t base = w << platform::WORD_SHIFT;
 
        if (bits == 0) { ++w; continue; }
 

        if (bits == ~size_t(0)) {
          size_t e = w + 1;
          while (e < words && live[e] == ~size_t(0)) ++e;
          dense(f, (e - w) * WORD_BITS, (cols + base)...);
          w = e;
          continue;
        }
 
        const size_t pop  = static_cast<size_t>(__builtin_popcountll(bits));
        const size_t runs = static_cast<size_t>(__builtin_popcountll(bits & ~(bits << 1)));
 
        if (pop >= MIN_AVG_RUN * runs) {
          while (bits) {
            const size_t lo  = static_cast<size_t>(__builtin_ctzll(bits));
            const size_t len = static_cast<size_t>(__builtin_ctzll(~(bits >> lo)));
            bits &= bits + (size_t(1) << lo); 
            dense(f, len, (cols + base + lo)...);
          }
        } else {

          while (bits) {
            const size_t i = base + static_cast<size_t>(__builtin_ctzll(bits));
            bits &= bits - 1;
            f(cols[i]...);
          }
        }
        ++w;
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

  class TaskQueue {
    public:
      TaskQueue() : m_head(0), m_tail(0), m_done(0), m_stop(false) {}
  
      // Owning thread only
      void push(Job* job) {
        const size_t t = __atomic_load_n(&m_tail, __ATOMIC_RELAXED);
        while (t - __atomic_load_n(&m_head, __ATOMIC_ACQUIRE) >= CAP) {
          if (!tryRun(0)) pause();
        }
        __atomic_store_n(&m_slots[t & MASK], job, __ATOMIC_RELAXED);
        __atomic_store_n(&m_tail, t + 1, __ATOMIC_RELEASE); // publish
      }

      // Run queue element
      bool tryRun(size_t thread) {
        if (thread >= __atomic_load_n(&m_active, __ATOMIC_RELAXED)) return false;
        size_t h = __atomic_load_n(&m_head, __ATOMIC_ACQUIRE);
        if (h == __atomic_load_n(&m_tail, __ATOMIC_ACQUIRE)) return false;

        Job* job = __atomic_load_n(&m_slots[h & MASK], __ATOMIC_RELAXED);
        if (!__atomic_compare_exchange_n(&m_head, &h, h + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return true; 

        job->run(thread);
        __atomic_fetch_add(&m_done, 1, __ATOMIC_RELEASE);
        return true;
      }

      // barrier
      void drain() {
        const size_t target = __atomic_load_n(&m_tail, __ATOMIC_RELAXED);
        while (__atomic_load_n(&m_done, __ATOMIC_ACQUIRE) != target) {
          if (!tryRun(0)) pause();
        }
      }

      void workerLoop(size_t thread) {
        while (!__atomic_load_n(&m_stop, __ATOMIC_RELAXED)) {
        if (thread >= __atomic_load_n(&m_active, __ATOMIC_RELAXED)) {
          std::this_thread::sleep_for(std::chrono::microseconds(20)); // park, don't spin
          continue;
        }
        if (!tryRun(thread)) pause();
        }
      }

      void stop() { __atomic_store_n(&m_stop, true, __ATOMIC_RELEASE); }

    void setActive(size_t n) { __atomic_store_n(&m_active, n, __ATOMIC_RELEASE); }

  private:
    alignas(64) size_t m_active = ~size_t(0);
    
    static void pause() { __builtin_ia32_pause(); }

    constexpr static size_t CAP  = 1024; 
    constexpr static size_t MASK = CAP - 1;

    alignas(64) size_t m_head; 
    alignas(64) size_t m_tail;
    alignas(64) size_t m_done;

    bool m_stop;
    Job* m_slots[CAP];
  };
}
