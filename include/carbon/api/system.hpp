#pragma once 

#include "carbon/api/job.hpp"
#include "carbon/meta/type_list.hpp"
#include "carbon/platform/allocator.hpp"
#include "carbon/platform/pageblock.hpp"
#include "carbon/world/archetype.hpp"
#include "carbon/world/entity.hpp"
#include "carbon/world/storage.hpp"
#include <algorithm>
#include <atomic>
#include <bitset>
#include <cstddef>
#include <array>
#include <cstdint>
#include <iostream>
#include <carbon/meta/filter.hpp>
#include <sys/mman.h>

namespace api {
  template <size_t...> struct Seq {};
  template <size_t N, size_t... Is> struct MakeSeq : MakeSeq<N - 1, N - 1, Is...> {};
  template <size_t... Is> struct MakeSeq<0, Is...> { using type = Seq<Is...>; };
  template <typename World> class Core;

  // System base class to inherit from 
  template <typename World> class System {
    public: 
      System() {}

      // Runs ST 
      virtual void update(float dt) = 0;
      virtual ~System() {}

    protected: 
      template<typename... Ts> world::Entity createEntity(Ts&&... components) {
        using Arch = world::Archetype<typename std::decay<Ts>::type...>;
        //static size_t archetypeIndex = world::getLocalArchetypeIndex<Arch, World>();

        constexpr size_t BLOCK_CAPACITY = ((world::BLOCK_SIZE - (Arch::length + 1) * platform::WORD_LENGTH) << 3) / ((meta::size_sum<typename std::decay<Ts>::type...>::value << 3) + 2);
        
        using Offsets = meta::canonical_offsets<BLOCK_CAPACITY, platform::WORD_LENGTH, typename Arch::canonical>;
       // std::cout << BLOCK_CAPACITY << std::endl;    

        // Fills up current block before recycling to ease tlb pressure
        // Thread template ensures each thread receives a unique block
        // Reduce static loads 
        static Cache<Arch> caches[world::THREAD_COUNT];  // all null/0
        Cache<Arch>& c = caches[m_thread];

        if (!c.m_context) {
          c.m_archetype = world::getLocalArchetypeIndex<Arch, World>();
          c.m_context   = m_storage->template allocator<Arch>(m_thread);
          c.m_allocator = &c.m_context->m_allocator;
          c.m_allocator->m_capacity = BLOCK_CAPACITY;

          c.m_block      = c.m_allocator->allocate();
          c.m_blockIndex = c.m_allocator->m_currentBlock;
          c.m_block->m_words = BLOCK_CAPACITY >> platform::WORD_SHIFT;

          c.m_context->m_ids     = meta::ids<typename Arch::canonical>::value;
          c.m_context->m_idCount = Arch::length;
          c.m_context->m_offsets = Offsets::value;

          ++m_cgen;  // so queries that have already run still see this block
          c.m_block->m_generation   = m_cgen;
          c.m_context->m_generation = m_cgen;
        }

        // Where there is a hole there is a goal 
        if (c.m_allocator->m_cursor < c.m_blockIndex) {          
          c.m_blockIndex = c.m_allocator->m_cursor;
          c.m_block      = c.m_allocator->at(c.m_blockIndex);
        }

        for (;;) {
          for (; c.m_block->m_waterline < (BLOCK_CAPACITY >> platform::WORD_SHIFT); c.m_block->m_waterline++) {
            size_t& word = reinterpret_cast<size_t*>(c.m_block->data())[c.m_block->m_waterline];
            if (~word == 0) continue;

            size_t shift = __builtin_ctzll(~word);
            word |= size_t(1) << shift;

            size_t index = (c.m_block->m_waterline << platform::WORD_SHIFT) | shift;
            unsigned char* base = reinterpret_cast<unsigned char*>(c.m_block->data());
            int expand[] = { 0, (storeIfData<Offsets, typename Arch::canonical>(base, index, std::forward<Ts>(components), std::is_empty<typename std::decay<Ts>::type>()), 0)... };            
            (void)expand;

            c.m_block->m_count++;

            world::Entity entity;
            entity.thread = m_thread;
            entity.archetype = c.m_archetype;
            entity.block = c.m_blockIndex;
            entity.index = index;

            return entity;
          }

          
          const bool fresh = refill(c.m_allocator, c.m_block, c.m_blockIndex);
          if (fresh) { ++m_cgen; c.m_block->m_generation = m_cgen; c.m_context->m_generation = m_cgen; }
        }
        // static size_t localArchetypeIndex = world::getLocalArchetypeIndex<Arch, World>();
      }

      void removeEntity(world::Entity entity) { 
        world::PagedAllocator& allocator = m_storage->allocator(entity.archetype * world::THREAD_COUNT + entity.thread)->m_allocator;
        platform::PageBlock* pb = allocator.at(entity.block);
        
        size_t word = entity.index >> platform::WORD_SHIFT;
        size_t shift = entity.index & (platform::WORD_LENGTH - 1);

        reinterpret_cast<size_t*>(pb->data())[word] &= ~(size_t(1) << shift);
        
        pb->m_waterline = std::min(word, pb->m_waterline); 
        
        if (pb->m_count-- < allocator.m_capacity && entity.block < allocator.m_cursor) 
          allocator.m_cursor = entity.block;      
      }
  
      // Queries belong to a system, the query() call is ST!! 
      template <typename... Ts, typename F> void query(F&& f) {
        using Query    = filter::Query<Ts...>;
        using Queries  = typename Query::queries;   // declared order, matches Job offsets[]

        static const world::ConflictSig cSig = [] {
          world::ConflictSig c = world::ConflictSig();
          meta::for_each_type<Queries>::apply(world::HashBits{c});
          return c;
        }();

        static size_t generation = 0;
        static size_t layer = [&] {
          for (size_t i = 0; i < m_layers; i++) {
            world::ConflictSig& sig = m_queries[i].m_sig;
            if (!sig.conflicts(cSig)) {
              sig.merge(cSig);
              return i;
            }
          }
          m_queries[m_layers].m_sig.merge(cSig);
          return m_layers++;
        }();

        static size_t index = world::getLocalQueryIndex<Query, F, World>();
        static size_t word  = index >> platform::WORD_SHIFT;
        static size_t shift = index & (platform::WORD_LENGTH - 1);

        m_queries[layer].m_queries[word] |= size_t(1) << shift; // Mark active

        if (generation < m_cgen) {
          const size_t archCount = world::worldArchetypeCounter<World>.load(std::memory_order_relaxed);

          for (size_t arch = 0; arch < archCount; arch++) {
            for (size_t thread = 0; thread < world::THREAD_COUNT; thread++) {
              world::AllocatorContext* ctx = m_storage->allocator(arch * world::THREAD_COUNT + thread);
              if (!ctx || ctx->m_generation < generation) continue;

              // Declared-order offsets for this archetype, or skip if it doesn't match
              size_t matched[Queries::length ? Queries::length : 1];
              if (!matches<Query>(*ctx, matched)) continue;

              size_t* offsets = nullptr; // only allocated if this context has new blocks

              for (auto* pb : ctx->m_allocator) {
                if (pb->m_generation <= generation) continue;

                if (!offsets) {
                  offsets = allocOffsets(Queries::length);
                  for (size_t i = 0; i < Queries::length; i++) offsets[i] = matched[i];
                }
                m_fa->pushJob(thread, Job::make<Queries>(f, index, offsets, pb));
              }
            }
          }

          generation = m_cgen;
        }
      }


    private: 
      constexpr static size_t ALLOCATOR_BLOCK_CAPACITY = world::BLOCK_SIZE / sizeof(world::PagedAllocator*);
      constexpr static size_t ALLOCATOR_BLOCK_CAPACITY_SHIFT = platform::log2_constexpr(ALLOCATOR_BLOCK_CAPACITY);

      size_t m_cgen = 1; // Creation gen 
      FrameArena* m_fa;
      size_t m_thread = 0; // Thread id for update()

      Job m_updateJob;
      // [Layer][Thread][BITSET]

      api::Layer m_queries[QUERY_CAP];
      size_t m_layers = 0; 

      template<typename Arch> struct Cache {
        world::AllocatorContext* m_context;
        world::PagedAllocator* m_allocator;
        platform::PageBlock*   m_block;
        
        size_t m_blockIndex;  
        size_t m_archetype;
      };

      template <typename Query> static bool matches(const world::AllocatorContext& ctx, size_t* out) {
        using Queries  = typename Query::queries;
        using Withs    = typename Query::withs;
        using Withouts = typename Query::withouts;

        const uint64_t* qIds  = meta::ids<Queries>::value;
        const uint64_t* wIds  = meta::ids<Withs>::value;
        const uint64_t* woIds = meta::ids<Withouts>::value;

        for (size_t i = 0; i < Queries::length; i++) {
          const size_t p = world::find_id(ctx.m_ids, ctx.m_idCount, qIds[i]);
          if (p == ctx.m_idCount) return false;
          out[i] = ctx.m_offsets[p];                 // canonical offset -> declared slot
        }
        for (size_t i = 0; i < Withs::length; i++)
          if (world::find_id(ctx.m_ids, ctx.m_idCount, wIds[i]) == ctx.m_idCount) return false;
        for (size_t i = 0; i < Withouts::length; i++)
          if (world::find_id(ctx.m_ids, ctx.m_idCount, woIds[i]) != ctx.m_idCount) return false;

        return true;
      }

      bool refill(world::PagedAllocator* allocator, platform::PageBlock*& block, size_t& blockIndex) __attribute__((noinline, cold)) {
        for (; allocator->m_cursor <= allocator->m_currentBlock; ++allocator->m_cursor) {
          platform::PageBlock* pb = allocator->at(allocator->m_cursor);
          if (pb->m_count >= (pb->m_words << platform::WORD_SHIFT)) continue;   // full = all usable words set
          block = pb; blockIndex = allocator->m_cursor;
          return false;
        }
          
        block = allocator->allocate();
        block->m_words = allocator->m_capacity >> platform::WORD_SHIFT;
        allocator->m_cursor = allocator->m_currentBlock;
        blockIndex = allocator->m_cursor;
        return true;
      }

      constexpr static size_t OFFSET_POOL_BYTES = 64 * 1024;
      size_t* m_offsetPool = static_cast<size_t*>(mmap(nullptr, OFFSET_POOL_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
      size_t  m_offsetUsed = 0;

      size_t* allocOffsets(size_t n) {
        if ((m_offsetUsed + n) * sizeof(size_t) > OFFSET_POOL_BYTES) __builtin_trap();
        size_t* p = m_offsetPool + m_offsetUsed;
        m_offsetUsed += n;
        return p;
      }

      template <typename Offsets, typename Canon, typename T> inline void storeIfData(unsigned char*, size_t, T&&, std::true_type /*empty*/) {}

      template <typename Offsets, typename Canon, typename T> inline void storeIfData(unsigned char* base, size_t i, T&& v, std::false_type) {
        storeComponent<Offsets, Canon>(base, i, std::forward<T>(v));
      }

      template <typename Offsets, typename Canon, typename T>
        static void storeComponent(unsigned char* base, size_t index, T&& value) {
          using D = typename std::decay<T>::type;
          const size_t offset = Offsets::value[meta::index_of<D, Canon>::value];
        ::new (static_cast<void*>(base + offset + index * sizeof(D))) D(std::forward<T>(value));
      }

      // Instance bound glabal allocator
      world::ArchetypeStorage<World>* m_storage;
      friend class api::Core<World>;
  };
}
