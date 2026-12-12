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
  template <typename World> class Core;

  // System base class to inherit from 
  template <typename World> class System {
    public: 
      System() {}

      // Runs ST 
      virtual void update(float dt) = 0;
      virtual ~System() {}

    protected: 
      template<size_t Thread, typename... Ts> world::Entity createEntity(Ts&&... components) {
        using Arch = world::Archetype<typename std::decay<Ts>::type...>;
        //static size_t archetypeIndex = world::getLocalArchetypeIndex<Arch, World>();

        constexpr size_t BLOCK_CAPACITY = ((world::BLOCK_SIZE - (Arch::length + 1) * platform::WORD_LENGTH) << 3) / ((meta::size_sum<typename std::decay<Ts>::type...>::value << 3) + 2);
        
        using Offsets = meta::canonical_offsets<BLOCK_CAPACITY, platform::WORD_LENGTH, typename Arch::canonical>;
       // std::cout << BLOCK_CAPACITY << std::endl;    

        // Fills up current block before recycling to ease tlb pressure
        // Thread template ensures each thread receives a unique block
        // Reduce static loads 
        static Cache<Thread, Arch> c = [this]{
          Cache<Thread, Arch> c;
          c.m_archetype  = world::getLocalArchetypeIndex<Arch, World>();
          
          c.m_context = m_storage->template allocator<Arch, Thread>();
          c.m_allocator  = &c.m_context->m_allocator;

          // Store signature
          meta::for_each_type<typename Arch::canonical>::apply(world::SetBits<world::WORDS, World>{c.m_context->m_sig});

          c.m_allocator->m_capacity = BLOCK_CAPACITY;

          c.m_block      = c.m_allocator->allocate();
          c.m_blockIndex = c.m_allocator->m_currentBlock;
          c.m_block->m_generation = m_cgen;

          c.m_block->m_words = BLOCK_CAPACITY >> platform::WORD_SHIFT;
          c.m_context->m_offsets = Offsets::value;
          c.m_context->m_generation = m_cgen; // Update to allocator map
    
          // std::cout << c.m_context->m_generation << std::endl;
          return c;
        }();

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
            entity.thread = Thread;
            entity.archetype = c.m_archetype;
            entity.block = c.m_blockIndex;
            entity.index = index;

            return entity;
          }

          refill(c.m_allocator, c.m_block, c.m_blockIndex);
          c.m_block->m_words = BLOCK_CAPACITY >> platform::WORD_SHIFT;

          m_cgen++;
          c.m_block->m_generation = m_cgen;
          c.m_context->m_generation = m_cgen;
        }
        // static size_t localArchetypeIndex = world::getLocalArchetypeIndex<Arch, World>();
      }

      void removeEntity(world::Entity entity) { 
        world::PagedAllocator* allocator = m_storage->allocator(entity.archetype * world::THREAD_COUNT + entity.thread)->m_allocator;
        platform::PageBlock* pb = allocator->at(entity.block);
        
        size_t word = entity.index >> platform::WORD_SHIFT;
        size_t shift = entity.index & (platform::WORD_LENGTH - 1);

        reinterpret_cast<size_t*>(pb->data())[word] &= ~(size_t(1) << shift);
        
        pb->m_waterline = std::min(word, pb->m_waterline); 
        
        if (pb->m_count-- < (allocator->m_capacity / 4) * 3 && entity.block < allocator->m_cursor) {
          allocator->m_cursor = entity.block;
        }
      }

      // Queries belong to a system, the query() call is ST!! 
      template <size_t Thread, typename... Ts, typename F> void query(F&& f) {
        using Query = filter::Query<Ts...>;
        static world::QuerySig<Query, World> qSig = world::QuerySig<Query, World>::get();
        static world::ConflictSig cSig = qSig.conflictSig();

        static size_t generation = 0;
        static size_t layer = [&] {
          for (size_t i = 0; i < m_layers; i ++) { // Build query sigs
            world::ConflictSig& sig = m_queries[layer].m_sig;
            if (!sig.conflicts(cSig)) {
              sig.merge(cSig);
              return i;
            }
          }

          m_queries[m_layers].m_sig.merge(cSig); 
          return m_layers++;
        }();

        static size_t index = world::getLocalQueryIndex<Query, World>();
        // Shouldnt exceed QUERY_CAP
    
        static size_t word = index >> platform::WORD_SHIFT;
        static size_t shift = index & (platform::WORD_LENGTH - 1);

        m_queries[layer].m_queries[word] |= size_t(1) << shift; // Mark active
        // Reset after running

        if (generation < m_cgen) { // Updated map requires reindexing
          // Loop over all threads 
          for (size_t arch = 0; arch < world::worldArchetypeCounter<World>.load(std::memory_order_relaxed); arch++) {
            for (size_t thread = 0; thread < world::THREAD_COUNT; thread++) {
              world::AllocatorContext* context = m_storage->allocator(arch * world::THREAD_COUNT + thread);
              
              if (!context || context->m_generation < generation) continue;
 
              bool valid = true; 
              for (size_t w = 0; w < world::WORDS; w++) {
                size_t req = qSig.m_queries[w] | qSig.m_withs[w];
                //qSig.debug();
                //std::cout << std::bitset<64>(context->m_sig[w]) <<std::endl;
                if ((req & context->m_sig[w]) != req || qSig.m_withouts[w] & context->m_sig[w]) valid = false;
              }
              
              if (valid) {            
                // Matching bitsets
                size_t* offsets = new size_t[Query::queries::length];
                size_t rank = 0;

                auto perm = meta::permutation<typename Query::queries, typename meta::sort_types<typename Query::queries>::type>::value;
                world::for_each_common(qSig.m_queries, context->m_sig, [&](size_t, size_t, size_t ib) {
                    offsets[perm[rank++]] = context->m_offsets[ib];
                    // Permutated to Ts...
                }); 

                // for (size_t i = 0; i < Query::queries::length; i++) {
                //  std::cout << i << ": " << offsets[i] << std::endl; 
                //}

                for (auto* pb : context->m_allocator) {
                  if (pb->m_generation > generation) {
                    // Emit to global FA 
                    //std::cout << "penis" << std::endl;
                    m_fa->pushJob(Thread, Job::make<typename Query::queries>(f, index, offsets, pb));
                  }
                }
              }
            }
          }

          generation = m_cgen;
        }
        //static world::Signature sig = [];
      } 

    private: 
      constexpr static size_t ALLOCATOR_BLOCK_CAPACITY = world::BLOCK_SIZE / sizeof(world::PagedAllocator*);
      constexpr static size_t ALLOCATOR_BLOCK_CAPACITY_SHIFT = platform::log2_constexpr(ALLOCATOR_BLOCK_CAPACITY);

      size_t m_cgen = 1; // Creation gen 
      FrameArena* m_fa;
 
      // [Layer][Thread][BITSET]

      api::Layer m_queries[QUERY_CAP];
      size_t m_layers = 0; 

      template<size_t Thread, typename Arch> struct Cache {
        world::AllocatorContext* m_context;
        world::PagedAllocator* m_allocator;
        platform::PageBlock*   m_block;
        
        size_t m_blockIndex;  
        size_t m_archetype;
      };

      void refill(world::PagedAllocator* allocator, platform::PageBlock*& block, size_t& blockIndex) __attribute__((noinline, cold)) {
        while (++allocator->m_cursor <= allocator->m_currentBlock) {
          platform::PageBlock* pb = allocator->at(allocator->m_cursor);
          if (pb->m_count >= (allocator->m_capacity / 4) * 3) continue; // Skip if block is more than 75% filled

          block = allocator->at(allocator->m_cursor);
          blockIndex = allocator->m_cursor;
          return;
        }
          
        block = allocator->allocate();
        allocator->m_cursor = allocator->m_currentBlock;
        blockIndex = allocator->m_cursor;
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
