#include "manager.h"

#include "platform/platform.h"
#include "runmanager/runmanager.h"
#include "script/script.h"

#include <exception>
#include <mutex>
#include <stack>
#include <thread>
#include <unordered_map>
#include <limits>

namespace Entities {
class EntityCounterOverflowException: public std::exception {
  public:
  EntityCounterOverflowException() {}

  const char* what() const noexcept override { return "EntityId counter overflow"; }
};

class Manager: public IManager {
  public:
  Manager() {
    m_tickThread = std::thread([this]() {
      Platform::SetCurrentThreadName("Entity ticker");

      auto curr = std::chrono::system_clock::now();
      auto prev = std::chrono::system_clock::now();

      while (RunManager::isRunning()) {
        prev = curr;
        curr = std::chrono::system_clock::now();

        DoEntityTicks(std::chrono::duration_cast<std::chrono::milliseconds>(curr - prev).count() / 1000.0);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }

      WaitPlayerThreads();
    });
  }

  ~Manager() {
    if (m_tickThread.joinable()) m_tickThread.join();
  }

  Entities::Base* AddEntity(std::unique_ptr<Entities::Base>&& entity) final {
    std::unique_lock lock(m_lock);

    EntityId freeId = -1;

    if (m_freeIds.size() > 0) {
      freeId = m_freeIds.top();
      m_freeIds.pop();
    } else {
      static EntityId entcounter = 0;
      if (entcounter == std::numeric_limits<EntityId>::max()) throw EntityCounterOverflowException();
      freeId = ++entcounter;
    }

    auto p    = m_loadedents.emplace(std::make_pair(freeId, std::move(entity)));
    auto eptr = p.first->second.get();
    eptr->_setEntId(freeId);

    if (!eptr->isPlayer()) {
      IterPlayers([eptr](Entities::PlayerBase* ply) -> bool {
        ply->addTrackedEntity(eptr);
        return true;
      });
    } else {
      ++m_playersCount;
    }

    eptr->onSpawned();

    return eptr;
  }

  Entities::Base* GetEntity(EntityId id) final {
    std::unique_lock lock(m_lock);

    auto it = m_loadedents.find(id);
    if (it == m_loadedents.end()) return nullptr;
    return it->second.get();
  }

  bool RemoveEntity(EntityId id) final {
    std::unique_lock lock(m_lock);

    auto it = m_loadedents.find(id);
    if (it == m_loadedents.end()) return false;
    it->second->m_shouldBeDestroyed = true;
    if (it->second->isPlayer()) --m_playersCount;
    return true;
  }

  bool IterPlayers(PlayerIterCallback cb) final {
    std::unique_lock lock(m_lock);

    for (auto it = m_loadedents.begin(); it != m_loadedents.end(); ++it) {
      if (auto entity = it->second.get()) {
        if (entity->isPlayer() && !cb(dynamic_cast<Entities::PlayerBase*>(entity))) return false;
      }
    }

    return true;
  }

  Entities::PlayerBase* getPlayerByName(const std::wstring& name) {
    Entities::PlayerBase* target;

    if (IterPlayers([&target, &name](Entities::PlayerBase* ply) -> bool {
          target = ply;
          return !Helper::stricmp(ply->getName(), name);
        }) == false)
      return target;

    return nullptr;
  }

  bool IterEntities(EntityIterCallback cb) final {
    std::unique_lock lock(m_lock);

    for (auto it = m_loadedents.begin(); it != m_loadedents.end(); ++it) {
      if (!cb(it->second.get())) return false;
    }

    return true;
  }

  void DoEntityTicks(double_t delta) {
    {
      std::unique_lock lock(m_lock);

      for (auto it = m_loadedents.begin(); it != m_loadedents.end();) {
        auto ent = it->second.get();
        ent->tick(delta);

        if (ent->isMarkedForDestruction()) {
          if (ent->isPlayer()) {
            IterPlayers([ent](Entities::PlayerBase* ply) -> bool {
              ply->removeTrackedEntity(ent);
              return true;
            });
          }

          accessScript().postEvent({ScriptEvent::onEntityDestroyed, it->second.get()});
          m_freeIds.push(it->second->getEntityId());
          it = m_loadedents.erase(it);
          continue;
        }

        ++it;
      }
    }

    {
      std::unique_lock lock(m_ptLock);
      for (auto it = m_playerThreads.begin(); it != m_playerThreads.end();) {
        if (it->second.canBeDestroyed) {
          auto& thread = it->second.thread;
          if (thread.joinable()) thread.join();
          it = m_playerThreads.erase(it);
          continue;
        }

        ++it;
      }
    }
  }

  void AddPlayerThread(std::thread&& thread, uint64_t ref) final {
    std::unique_lock lock(m_ptLock);
    m_playerThreads.emplace(std::make_pair(ref, std::move(thread)));
  }

  void RemovePlayerThread(uint64_t ref) final {
    if (!RunManager::isRunning()) return;
    std::unique_lock lock(m_ptLock);

    for (auto it = m_playerThreads.begin(); it != m_playerThreads.end(); ++it) {
      if (it->first == ref) {
        it->second.canBeDestroyed = true;
        return;
      }
    }
  }

  uint32_t GetPlayersCount() const final { return m_playersCount; }

  void WaitPlayerThreads() {
    std::unique_lock lock(m_ptLock);
    for (auto it = m_playerThreads.begin(); it != m_playerThreads.end();) {
      if (it->second.thread.joinable()) it->second.thread.join();
      it = m_playerThreads.erase(it);
    }
  }

  void finish() final {
    if (m_tickThread.joinable()) m_tickThread.join();
  }

  private:
  struct PlayerThread {
    std::thread thread;
    bool        canBeDestroyed;
  };

  std::atomic<uint32_t> m_playersCount;

  std::thread          m_tickThread;
  std::recursive_mutex m_lock;

  std::unordered_map<EntityId, std::unique_ptr<Entities::Base>> m_loadedents;
  std::stack<EntityId>                                          m_freeIds;

  std::recursive_mutex                       m_ptLock;
  std::unordered_map<uint64_t, PlayerThread> m_playerThreads;
};

namespace Access {
IManager& manager() {
  static Manager inst;
  return inst;
}
} // namespace Access

} // namespace Entities
