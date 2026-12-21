#pragma once 

#include "carbon/api/job.hpp"
#include "carbon/api/system.hpp"
#include "carbon/platform/allocator.hpp"
#include "carbon/world/archetype.hpp"
#include "carbon/world/storage.hpp"
#include <cstring>
#include <memory>
#include <sys/mman.h>
#include <thread>

namespace api {
 
  // Instance data
  template <typename World> class Core {
    public:

      constexpr static size_t workers = world::THREAD_COUNT > 1 ? world::THREAD_COUNT - 1 : 0;
      std::thread m_workers[workers];
      
      Core() {
        for (size_t i = 0; i < workers; i++) 
          m_workers[i] = std::thread([this, i] { m_queue.workerLoop(i + 1); });
        }
      ~Core() {
        m_queue.stop();
        for (size_t i = 0; i < workers; i++) {
          m_workers[i].join();
        }
      }

      template <typename Sys> void registerSystem() {
        Sys s;
        static void* mem = mmap(nullptr, world::BLOCK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        Sys* sys = ::new (mem) Sys;  
        sys->m_storage = &m_storage;
        sys->m_fa = &m_fa;
        m_systems[m_count++] = sys;
         
        //sys->update(0.0f);
        return;
      }

      static void runSystem(const Job& j, size_t thread) {
        System<World>* sys = static_cast<System<World>*>(j.m_ctx);
        sys->m_thread = thread;
        sys->update(j.m_dt);
      }

      void tick() {
        m_queue.setActive(std::min<size_t>(m_count, world::UPDATE_THREADS));
        for (size_t c = 0; c < m_count; c++) {
          System<World>* sys = m_systems[c];
          Job& job  = sys->m_updateJob;
          job.m_fn  = &runSystem;  
          job.m_ctx = sys;
          job.m_dt  = 0.0f;
          m_queue.push(&job);
        }

        m_queue.drain(); // Wait for update() calls to finish

        //std::cout <<  sizeof(Layer) * QUERY_CAP << std::endl;
        memset(&m_layers, 0, sizeof(Layer) * QUERY_CAP);
   
        static bool toggle = true;
    
        m_layer = 0;
        for (bool pending = true; pending && m_layer < QUERY_CAP; ++m_layer) {
          pending = false;
          Layer& g = m_layers[m_layer];
          for (size_t c = 0; c < m_count; c++) {
            System<World>* sys = m_systems[c];
            for (size_t l = 0; l < sys->m_layers; l++) {
              Layer& L = sys->m_queries[l];
              if (L.m_cached == toggle) continue;
              if (g.m_sig.conflicts(L.m_sig)) { pending = true; continue; }
              g.m_sig.merge(L.m_sig);
              for (size_t i = 0; i < QUERY_WORDS; i++) g.m_queries[i] |= L.m_queries[i];
              L.m_cached = toggle;
            }
          }
        }

        m_queue.setActive(world::THREAD_COUNT);
        for (size_t l = 0; l < m_layer; l++) {
          Layer& gLayer = m_layers[l];

          for (size_t t = 0; t < world::THREAD_COUNT; t++) {
            for (size_t j = 0; j < m_fa.count(t); j++) {
              Job& job = m_fa.at(j, t);

              size_t word  = job.m_query >> platform::WORD_SHIFT;
              size_t shift = job.m_query & (platform::WORD_LENGTH - 1);

              if (gLayer.m_queries[word] & (size_t(1) << shift)) m_queue.push(&job);
            }
          }

          m_queue.drain(); 
        }        

        for (size_t c = 0; c < m_count; c++) {
          System<World>* sys = m_systems[c];
          for (size_t l = 0; l < sys->m_layers; l++)
            memset(sys->m_queries[l].m_queries, 0, sizeof(sys->m_queries[l].m_queries));
        }

        toggle = !toggle;
      }

      void debug() {
        for (size_t i = 0; i < m_layer; i ++) {
          std::cout << "/// LAYER " << i << ": ";
          for (size_t j = 0; j < QUERY_WORDS; j++) {
            std::cout << std::bitset<64>(m_layers[i].m_queries[j]) << " ";
          }
          std::cout << std::endl;  
        }
      }

    private:
      System<World>* m_systems[256]; //System<World>*[256];
      size_t m_count = 0;
     
      api::FrameArena m_fa; // Per frame context
      world::ArchetypeStorage<World> m_storage;
      TaskQueue m_queue;

      Layer m_layers[QUERY_CAP] {};
      size_t m_layer = 0;
  };
}
