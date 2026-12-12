#pragma once 

#include "carbon/api/job.hpp"
#include "carbon/api/system.hpp"
#include "carbon/platform/allocator.hpp"
#include "carbon/world/archetype.hpp"
#include "carbon/world/storage.hpp"
#include <cstring>
#include <memory>
#include <sys/mman.h>

namespace api {
 
  // Instance data
  template <typename World> class Core {
    public: 
      Core() {}
      ~Core() {}
    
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

      void tick() {
        for (size_t c = 0; c < m_count; c++) {
          m_systems[c]->update(0.0f); 
        }

        // Expand into execution layers
        //std::cout <<  sizeof(Layer) * QUERY_CAP << std::endl;
        memset(&m_layers, 0, sizeof(Layer) * QUERY_CAP);
        
        for (size_t t = 0; t < m_layer; t ++) {       
          Layer& gLayer = m_layers[t]; 

          for (size_t c = 0; c < m_count; c++) {
            System<World>* sys = m_systems[c];
          
            for (size_t l = 0; l < sys->m_layers; l++) { 
              Layer& lLayer = sys->m_queries[l];

              if (!lLayer.m_cached && !gLayer.m_sig.conflicts(lLayer.m_sig)) {
                gLayer.m_sig.merge(lLayer.m_sig);
                for (size_t i = 0; i < QUERY_WORDS; i++) gLayer.m_queries[i] |= lLayer.m_queries[i];             
                lLayer.m_cached = true;
              }
            }
          }
        }

        for (size_t l = 0; l < m_layer; l++) {
          Layer& gLayer = m_layers[l];
          for (size_t j = 0; j < m_fa.count(0); j++) {
            Job& job = m_fa.at(j, 0);
            
            size_t word = job.m_query >> platform::WORD_SHIFT;
            size_t shift = job.m_query & (platform::WORD_LENGTH - 1);

            if (gLayer.m_queries[word] & (size_t(1) << shift)) job.run();
          } 
        }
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

      Layer m_layers[QUERY_CAP] {};
      size_t m_layer = 5;
  };
}
