#include "sim/entity_store.hpp"

#include <utility>

#include <limits>
#include <stdexcept>

namespace florr::sim {
namespace {
constexpr std::uint32_t reserved_slot = 0;
constexpr std::uint32_t maximum_generation = std::numeric_limits<std::uint32_t>::max();
}  // namespace

EntityStore::EntityStore(core::WorldInstanceId world) : world_(world) {
  if (!world.valid()) {
    throw std::invalid_argument("EntityStore requires a valid world instance");
  }
  slots_.emplace_back();  // slot 0 is never allocated.
}

core::EntityId EntityStore::insert(core::LifeId life, core::Vec2 position) {
  if (!life.valid()) {
    throw std::invalid_argument("EntityStore requires a valid life");
  }
  if (!position.finite()) {
    throw std::invalid_argument("EntityStore position must be finite");
  }
  std::uint32_t slot = reserved_slot;
  if (!free_.empty()) {
    slot = free_.back();
    free_.pop_back();
  } else {
    if (slots_.size() >= std::numeric_limits<std::uint32_t>::max()) {
      throw std::length_error("EntityStore slot space exhausted");
    }
    slot = static_cast<std::uint32_t>(slots_.size());
    slots_.emplace_back();
  }
  auto& entry = slots_[slot];
  entry.body = Body{core::EntityId{world_, slot, entry.generation}, life, position, {1, 0}, true};
  ++size_;
  return entry.body->id;
}

Body* EntityStore::find(core::EntityId id) {
  return const_cast<Body*>(std::as_const(*this).find(id));
}

const Body* EntityStore::find(core::EntityId id) const {
  if (id.world != world_ || id.slot == reserved_slot || id.slot >= slots_.size()) {
    return nullptr;
  }
  const auto& entry = slots_[id.slot];
  if (entry.generation != id.generation || !entry.body) {
    return nullptr;
  }
  return &*entry.body;
}

const Body* EntityStore::find_slot(std::size_t slot) const {
  if (slot == reserved_slot || slot >= slots_.size()) {
    return nullptr;
  }
  const auto& entry = slots_[slot];
  return entry.body ? &*entry.body : nullptr;
}

bool EntityStore::erase(core::EntityId id) {
  if (id.world != world_ || id.slot == reserved_slot || id.slot >= slots_.size()) {
    return false;
  }
  auto& entry = slots_[id.slot];
  if (entry.generation != id.generation || !entry.body) {
    return false;
  }
  entry.body.reset();
  --size_;
  if (entry.generation == maximum_generation) {
    // A wrapped generation could alias a stale identity, so the slot retires
    // instead of being reused.
    return true;
  }
  ++entry.generation;
  free_.push_back(id.slot);
  return true;
}

std::vector<Body> EntityStore::snapshot() const {
  std::vector<Body> bodies;
  bodies.reserve(size_);
  for (const auto& entry : slots_) {
    if (entry.body) {
      bodies.push_back(*entry.body);
    }
  }
  return bodies;
}

void EntityStore::clear() {
  slots_.clear();
  slots_.emplace_back();
  free_.clear();
  size_ = 0;
}

}  // namespace florr::sim
