#include "world/world_instance.hpp"

#include "world/combat_math.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace florr::world {
namespace {

constexpr double poison_tick_floor = 1e-6;
constexpr double aggro_memory_seconds = 6;
constexpr double local_soil_speed_multiplier = 0.9;

double contact_damage(const EntityProfile& source, double damage) {
  if (source.kind != EntityKind::petal && source.kind != EntityKind::projectile) {
    return damage;
  }
  return source.max_health > 0
             ? damage * std::clamp(source.health / source.max_health, 0.0, 1.0)
             : 0;
}

int rarity_gap(Rarity stronger, Rarity weaker) {
  return static_cast<int>(client_rarity(stronger)) - static_cast<int>(client_rarity(weaker));
}

double web_slow_factor(Rarity web, Rarity target, bool electric, bool hostile) {
  // Spider-Web records both Legendary and Mythic trails holding a flower at
  // about 93.75 / 312.5 = 30% speed. Other hostile ordinary webs share this fit.
  if (hostile && !electric) return 0.3;
  const int gap = rarity_gap(web, target);
  if (electric) {
    // Only gaps one and two are stated in the wiki. This linear continuation
    // for the other gaps is a local fit, not a recovered server formula.
    return std::clamp(0.825 - 0.025 * gap, 0.10, 1.0);
  }
  // Garden-3 isolates Ultra petal Web against C/U/R targets. This exponential
  // curve reproduces their steady speeds; other gaps remain an empirical fit.
  return std::pow(0.7, std::pow(1.5, gap));
}

}  // namespace

const MobBehavior& WorldInstance::behavior(Mob kind) const {
  return catalog_->mob_behavior(kind);
}
const PetalBehavior& WorldInstance::petal_behavior(Petal kind) const {
  return catalog_->petal_behavior(kind);
}

PlayerStats& WorldInstance::stats(core::LifeId life) {
  return stats_[life];
}

bool WorldInstance::is_magic_petal(Petal kind) const {
  switch (kind) {
    case Petal::magic_missile:
    case Petal::magic_bubble:
    case Petal::magic_cactus:
    case Petal::magic_cotton:
    case Petal::magic_leaf:
    case Petal::magic_eye:
    case Petal::magic_stick:
    case Petal::magic_stinger:
    case Petal::blueberries:
      return true;
    default:
      return false;
  }
}

double WorldInstance::mana_cost(const PetalSlot& slot) const {
  if (!is_magic_petal(slot.kind)) {
    return 0;
  }
  const auto* rules = definition_for_rarity(slot.kind, slot.rarity);
  if (rules != nullptr) {
    if (const auto found = rules->attributes.find("spawn_mana_cost");
        found != rules->attributes.end()) {
      return found->second;
    }
  }
  // LOCAL-CHOICE: magic petals need a cost even where the wiki is silent.
  return 20.0;
}

void WorldInstance::update_mana(double dt) {
  for (const auto& [account, player] : players_.records()) {
    (void)account;
    if (player.phase != sim::PlayerPhase::alive) {
      continue;
    }
    const auto found = stats_.find(player.life);
    const double maximum = found == stats_.end() ? 0.0 : found->second.max_mana;
    auto& mana = mana_[player.life];
    if (maximum <= 0) {
      mana = 0;
      continue;
    }
    if (mana <= 0 && found != stats_.end() && found->second.mana_regen <= 0) {
      // No mana source yet: stay empty until an Orb is consumed.
      mana = std::min(mana, maximum);
      continue;
    }
    mana = std::min(maximum, mana + found->second.mana_regen * dt);
  }
}

int WorldInstance::absorb_charges(core::LifeId life) const {
  if (petals_disabled(life)) return 0;
  int total = 0;
  for (const auto& slot : petal_slots_) {
    if (slot.owner_life == life && slot.kind == Petal::nazar && petal_enabled(slot)) {
      total += slot.charges;
    }
  }
  return total;
}

PlayerStats WorldInstance::player_stats(core::LifeId life) const {
  const auto found = stats_.find(life);
  return found == stats_.end() ? PlayerStats{} : found->second;
}

WorldInstance::PetalSlot* WorldInstance::active_root(core::LifeId life) {
  return const_cast<PetalSlot*>(static_cast<const WorldInstance&>(*this).active_root(life));
}

const WorldInstance::PetalSlot* WorldInstance::active_root(core::LifeId life) const {
  if (petals_disabled(life)) return nullptr;
  const PetalSlot* result = nullptr;
  for (const auto& slot : petal_slots_) {
    if (slot.owner_life != life || slot.kind != Petal::root || slot.copy_index != 0 ||
        !petal_enabled(slot)) continue;
    if (!result || client_rarity(slot.rarity) > client_rarity(result->rarity) ||
        (slot.rarity == result->rarity && slot.loadout_slot < result->loadout_slot)) {
      result = &slot;
    }
  }
  return result;
}

void WorldInstance::recompute_player_stats(core::LifeId life) {
  PlayerStats result;
  const auto* owner = players_.find_life(life);
  const auto talent = owner ? talent_stats(owner->account) : TalentEffects{};
  result.luck = talent.luck;
  result.vision_delta = 0;
  double petal_vision = 0;
  double powder_speed = 0;
  double clover_luck = 0;
  double poo_reduction = 0;
  double health_multiplier = 1;
  result.heal_multiplier = talent.medic;
  result.reload_multiplier = talent.reload;
  const auto* root = active_root(life);
  for (auto& slot : petal_slots_) {
    if (slot.owner_life != life || slot.kind == Petal::none || slot.copy_index > 0 ||
        !petal_enabled(slot) || petals_disabled(life)) {
      continue;
    }
    const auto& behavior_value = petal_behavior(slot.kind);
    if (behavior_value.defined) {
      const auto& buff = behavior_value.buff;
      if (slot.kind != Petal::powder) result.speed_multiplier *= buff.speed_multiplier;
      if (slot.kind != Petal::soil && slot.kind != Petal::air) result.size_delta += buff.size_delta;
      if (slot.kind != Petal::antennae && slot.kind != Petal::mecha_antennae)
        result.vision_delta += buff.vision_delta;
      result.pickup_multiplier *= buff.pickup_multiplier;
      if (slot.kind != Petal::clover) result.luck += buff.luck;
      result.heal_multiplier *= buff.heal_multiplier;
      result.aggro_multiplier *= buff.aggro_multiplier;
      result.body_damage += buff.body_damage;
      result.damage_multiplier *= buff.damage_multiplier;
      if (slot.kind != Petal::golden_leaf) result.reload_multiplier *= buff.reload_multiplier;
      result.armor += buff.armor;
      result.shield_conversion += buff.shield_conversion;
      result.poison_resistance += buff.poison_resistance;
      result.extra_drop_chance += buff.extra_drop_chance;
      result.mana += buff.mana;
    }
    // Numbers that the catalogue states as tooltip attributes drive the
    // remaining derived stats so the data stays in one place.
    const auto* rules = definition_for_rarity(slot.kind, slot.rarity);
    const auto attribute = [&](std::string_view key, double fallback) {
      if (rules == nullptr) {
        return fallback;
      }
      const auto found = rules->attributes.find(std::string(key));
      return found == rules->attributes.end() ? fallback : found->second;
    };
    switch (slot.kind) {
      case Petal::air:
        result.size_delta += attribute("flower_radius", 0);
        break;
      case Petal::soil:
        result.size_delta += attribute("flower_radius", 0);
        result.max_health_bonus += attribute("flower_health", 0);
        // LOCAL: the current wiki confirms a stacking movement penalty, but
        // neither the exported tooltip nor these recordings recover its value.
        result.speed_multiplier *= local_soil_speed_multiplier;
        break;
      case Petal::cactus:
        result.max_health_bonus += attribute("flower_health", 0);
        break;
      case Petal::relic:
        result.max_health_bonus += attribute("flower_health_perc", 0) * 100.0;
        break;
      case Petal::faster:
        result.orbit_speed_multiplier += attribute("rotation_speed", 0);
        break;
      case Petal::third_eye:
        // Client AttackRange is an additive distance, shared with Reach only
        // by extending offensive petals. petal_enabled selects the best tier.
        result.attack_range_bonus = std::max(result.attack_range_bonus, attribute("attack_range", 0));
        break;
      case Petal::powder:
        if (const auto* active = profile(slot.entity); active && active->health > 0) {
          powder_speed = std::max(powder_speed, attribute("movement_speed", 0));
        }
        break;
      case Petal::antennae:
      case Petal::mecha_antennae:
        petal_vision = std::max(petal_vision, attribute("extra_vision", 0));
        break;
      case Petal::goggles:
        result.vision_delta -= attribute("vision_reduction", 0);
        break;
      case Petal::clover:
        clover_luck = std::max(clover_luck, attribute("luck", 0));
        result.extra_drop_chance += attribute("extra_drop_chance", 0);
        break;
      case Petal::basil:
        if (const auto* active = profile(slot.entity); active && active->health > 0 &&
            (!owner || !profile(owner->body) ||
             profile(owner->body)->status.burrow_until <= elapsed_)) {
          result.heal_multiplier += attribute("heal_bonus", 0);
        }
        break;
      case Petal::amulet:
        result.shield_conversion += attribute("overheal_conversion", 0);
        break;
      case Petal::talisman:
        result.evasion = 1 - (1 - result.evasion) * (1 - attribute("flower_evasion", 0));
        break;
      case Petal::sponge:
        health_multiplier *= 1 - attribute("flower_health_perc_neg", 0.5);
        break;
      case Petal::lotus:
        result.poison_negation_per_second += attribute("poison_resistance", 0);
        break;
      case Petal::root:
        // Root is unstackable; only the highest rarity equipped Root applies.
        if (&slot == root) result.armor += attribute("flower_armor", 0) * slot.charges;
        break;
      case Petal::golden_leaf:
        result.reload_multiplier *= std::max(0.0, 1.0 - attribute("reload_perc", 0));
        break;
      case Petal::dead_leaf:
        result.reload_multiplier *= 1.0 + attribute("reload_perc_inc", 0);
        break;
      case Petal::cutter:
        result.body_damage += attribute("body_damage", 0);
        break;
      case Petal::orb:
        result.mana += attribute("mana", 0);
        result.max_mana += attribute("base_max_mana", 0);
        break;
      case Petal::magic_leaf:
        result.max_mana += attribute("base_max_mana", 0);
        result.mana_regen += attribute("mana_per_second", 0);
        break;
      case Petal::magic_cactus:
        result.max_mana += attribute("max_mana", 0);
        break;
      case Petal::magnet:
        if (const auto* active = profile(slot.entity); active && active->health > 0 &&
            (!owner || !profile(owner->body) ||
             profile(owner->body)->status.burrow_until <= elapsed_)) {
          result.pickup_bonus = std::max(result.pickup_bonus, attribute("pick_up_range", 0));
        }
        break;
      case Petal::poo:
        if (const auto* active = profile(slot.entity); active && active->health > 0) {
          poo_reduction = std::max(poo_reduction, attribute("mob_aggro_range", 0));
        }
        break;
      case Petal::disc:
        result.collision_resistance += attribute("collision_damage_resistance", 0);
        break;
      case Petal::lentil:
        result.petal_attraction += attribute("petal_attraction_range", 0);
        break;
      default:
        break;
    }
  }
  result.speed_multiplier *= 1 + powder_speed;
  result.luck += clover_luck;
  result.aggro_multiplier *= std::max(0.0, 1.0 - poo_reduction);
  result.vision_delta = std::max(-0.9, result.vision_delta + std::max(talent.vision, petal_vision));
  result.evasion = std::clamp(result.evasion, 0.0, std::nextafter(1.0, 0.0));
  result.collision_resistance = std::clamp(result.collision_resistance, 0.0, 0.95);
  result.poison_resistance = std::clamp(result.poison_resistance, 0.0, 1.0);
  stats_[life] = result;
  if (const auto* player = players_.find_life(life)) {
    if (auto* value = profile(player->body)) {
      value->armor = result.armor;
      const auto base = level_base_stats(player_level(player->account));
      value->damage = base.body_damage * talent.body_damage + result.body_damage;
      const double radius = player_radius + result.size_delta;
      const auto* body = store_.find(player->body);
      // Air/Soil growth waits until the larger disc fits, as described by the
      // original petal rules. Never strand an enlarged flower inside a wall.
      if (radius <= value->radius ||
          (body && position_available(body->position, radius, body->id))) {
        value->radius = radius;
      }
      value->display_radius = value->radius;
      value->evasion = result.evasion;
      const double maximum =
          (level_health(player_level(player->account), talent.health) + result.max_health_bonus) *
          health_multiplier;
      const double previous_maximum = value->max_health;
      value->max_health = maximum;
      // Cactus/Soil growth preserves the flower's health percentage.
      if (previous_maximum > 0 && maximum > previous_maximum && value->health > 0) {
        value->health *= maximum / previous_maximum;
      }
      value->health = std::clamp(value->health, 0.0, maximum);
      if (result.shield > 0) {
        value->status.shield = std::max(value->status.shield, result.shield);
        value->status.shield_max = std::max(value->status.shield_max, result.shield);
      }
    }
  }
}

void WorldInstance::provoke_mobs(core::EntityId source, core::AccountId owner, core::LifeId life,
                                 core::Vec2 position, double radius, bool force) {
  for (auto& [entity, brain] : mob_brains_) {
    (void)source;
    const auto* body = store_.find(entity);
    auto* mob = profile(entity);
    if (!body || !mob || mob->kind != EntityKind::mob || !body->alive) {
      continue;
    }
    if ((body->position - position).length() > radius) {
      continue;
    }
    if (!brain.behavior) {
      continue;
    }
    const bool gated =
        brain.behavior->aggro_min_rarity &&
        client_rarity(mob->rarity) < client_rarity(*brain.behavior->aggro_min_rarity);
    const auto kind = brain.behavior->aggro;
    if (brain.behavior->mechanic("neverLeavesPassive", 0) != 0) continue;
    if (kind == MobAggro::ally || kind == MobAggro::npc || kind == MobAggro::object) {
      continue;
    }
    if (kind == MobAggro::passive && !force) {
      continue;
    }
    if (gated && !force) {
      continue;
    }
    brain.aggro = true;
    brain.provoked = true;
    brain.memory_until = elapsed_ + aggro_memory_seconds;
    if (!brain.target.valid()) {
      for (const auto& [account, player] : players_.records()) {
        (void)account;
        if (player.phase == sim::PlayerPhase::alive && player.life == life) {
          brain.target = player.body;
          break;
        }
      }
    }
    (void)owner;
    record("provoked", entity, body->life, body->position, radius, force ? "forced" : "aura",
           source, owner, life);
  }
}

void WorldInstance::apply_damage(const DamageEvent& event) {
  if (!event.target.valid()) {
    return;
  }
  pending_health_.push_back(event);
}

void WorldInstance::apply_contact_damage(core::EntityId attacker, core::EntityId target,
                                         EntityProfile& source, EntityProfile& victim,
                                         std::string cause) {
  DamageEvent event;
  event.target = target;
  event.attacker = attacker;
  event.owner = source.owner;
  event.attacker_life = source.owner_life;
  event.amount = -contact_damage(source, source.damage);
  if (source.petal == Petal::dice && source.owner_life.valid()) {
    const double chance = std::clamp(0.05 + 0.04 * player_stats(source.owner_life).luck, 0.0, 1.0);
    if (rng_.unit(core::RngStream::effects) < chance) {
      event.amount *= 35;
      record("dice-critical", attacker, source.owner_life, store_.find(attacker)->position,
             -event.amount, "luck");
    }
  }
  event.kind = DamageKind::physical;
  event.cause = std::move(cause);
  event.slow_factor = source.slow_on_hit;
  event.slow_seconds = source.slow_seconds;
  event.slow_electric = source.slow_electric;
  event.slow_rarity = source.rarity;
  event.armor_debuff = source.armor_debuff_on_hit;
  event.armor_debuff_seconds = source.armor_debuff_seconds;
  event.armor_debuff_stacks = source.armor_debuff_stacks;
  event.heal_reduction = source.heal_reduction_on_hit;
  event.heal_reduction_seconds = source.heal_reduction_seconds;
  event.poison_dps = source.poison_on_hit;
  event.poison_seconds = source.poison_seconds;
  event.poison_mob = source.mob;
  if (source.kind == EntityKind::player) {
    const auto talents = talent_stats(source.owner);
    event.poison_dps = std::max(event.poison_dps, source.damage * talents.body_poison);
    event.poison_seconds = talents.body_poison > 0 ? talents.body_poison_seconds : event.poison_seconds;
  }
  event.chain = source.chain_bounces;
  event.chain_damage = source.chain_damage;
  (void)victim;
  apply_damage(event);
}

void WorldInstance::update_statuses(double dt) {
  for (auto& [entity, value] : profiles_) {
    auto* body = store_.find(entity);
    if (!body || !body->alive) {
      continue;
    }
    // The head alone integrates poison; segment status is a mirrored view.
    if (value.health_owner.valid()) continue;
    if (value.kind == EntityKind::petal && value.petal == Petal::sponge) {
      // Each incoming hit has its own constant-rate repayment window. New
      // damage does not restart the timer of damage already stored in Sponge.
      const auto* owner = players_.find_life(value.owner_life);
      value.petal_counter = 0;
      for (auto& debt : value.sponge_damage) {
        const double repayment = std::min(debt.remaining, debt.per_second * dt);
        debt.remaining = std::max(0.0, debt.remaining - repayment);
        value.petal_counter += debt.remaining;
        if (owner && owner->phase == sim::PlayerPhase::alive && repayment > 0) {
          DamageEvent event;
          event.target = owner->body;
          event.attacker = entity;
          event.amount = -repayment;
          // Retain electricity so Rubber can absorb delayed lightning. Other
          // repayments bypass armor/evasion and cannot charge another Sponge.
          event.kind = debt.lightning ? DamageKind::lightning : DamageKind::true_damage;
          event.cause = "sponge-repayment";
          apply_damage(event);
        }
      }
      std::erase_if(value.sponge_damage,
                    [](const auto& debt) { return debt.remaining <= 1e-9; });
    }
    // Integrate the last partial poison interval before expiring it. Select
    // the strongest effect per source group on each expiry boundary, while
    // preserving independent players/species and their damage attribution.
    const double start = elapsed_ - dt;
    if (!value.status.poison_effects.empty()) {
      std::vector<double> boundaries{start, elapsed_};
      for (const auto& effect : value.status.poison_effects) {
        if (effect.until > start && effect.until < elapsed_) boundaries.push_back(effect.until);
      }
      std::sort(boundaries.begin(), boundaries.end());
      boundaries.erase(std::unique(boundaries.begin(), boundaries.end()), boundaries.end());
      for (std::size_t i = 1; i < boundaries.size(); ++i) {
        const double interval_start = boundaries[i - 1];
        const double width = boundaries[i] - interval_start;
        std::map<decltype(PoisonEffect{}.group()), const PoisonEffect*> groups;
        for (const auto& effect : value.status.poison_effects) {
          if (effect.until <= interval_start || effect.dps <= poison_tick_floor) continue;
          auto& best = groups[effect.group()];
          if (!best || effect.dps > best->dps) best = &effect;
        }
        for (const auto& [key, effect] : groups) {
          (void)key;
          DamageEvent event;
          event.target = entity;
          event.attacker = effect->source;
          event.attacker_life = effect->life;
          event.owner = effect->owner;
          event.amount = -effect->dps * width;
          event.kind = DamageKind::poison;
          event.interval_seconds = width;
          event.interval_start = interval_start;
          event.cause = "poison";
          apply_damage(event);
        }
      }
    }
    // Scalar status values are also used by synthetic fixtures and transfers.
    if (value.status.poison_effects.empty() && value.status.poison_dps > poison_tick_floor &&
        value.status.poison_until > start) {
      const double width = std::min(elapsed_, value.status.poison_until) - start;
      DamageEvent event;
      event.target = entity;
      event.attacker = value.status.poison_source;
      event.attacker_life = value.status.poison_life;
      if (const auto* owner = players_.find_life(event.attacker_life)) event.owner = owner->account;
      event.amount = -value.status.poison_dps * width;
      event.kind = DamageKind::poison;
      event.interval_seconds = width;
      event.interval_start = start;
      event.cause = "poison";
      apply_damage(event);
    }
    value.status.expire(elapsed_);
    if (value.kind == EntityKind::player && value.status.shield > 0) {
      // LOCAL-CHOICE: Shell establishes proportional shield decay, but the
      // recording/wiki do not identify its constant. Use a 0.1/s decay rate.
      value.status.shield *= std::exp(-0.1 * dt);
      if (value.status.shield < 1e-6) value.status.shield = 0;
    }
    if (value.map_object == MapObjectKind::target_dummy) {
      value.health = value.max_health;
      value.knockback = {};
    }
    if (value.kind == EntityKind::mob) {
      if (value.invisible && value.status.poisoned(elapsed_)) {
        value.invisible = false;
      }
    }
  }
}

void WorldInstance::release_petal_effects(core::EntityId entity) {
  auto* petal = profile(entity);
  if (!petal || petal->petal != Petal::sponge || petal->sponge_damage.empty()) return;
  const auto* owner = players_.find_life(petal->owner_life);
  const auto* flower = owner ? profile(owner->body) : nullptr;
  for (const auto& debt : petal->sponge_damage) {
    if (!owner || owner->phase != sim::PlayerPhase::alive || !flower || flower->health <= 0 ||
        debt.remaining <= 0) continue;
    DamageEvent event;
    event.target = owner->body;
    event.attacker = entity;
    event.amount = -debt.remaining;
    event.kind = debt.lightning ? DamageKind::lightning : DamageKind::true_damage;
    event.cause = "sponge-destroyed";
    apply_damage(event);
  }
  // Clearing before erasure also makes nested cleanup idempotent.
  petal->sponge_damage.clear();
  petal->petal_counter = 0;
}

void WorldInstance::update_projectiles(double dt) {
  std::vector<core::EntityId> expired;
  std::vector<core::EntityId> landed_webs;
  for (auto& [entity, value] : profiles_) {
    auto* body = store_.find(entity);
    if (value.web_flight && body && body->alive) {
      const double decay = std::pow(0.992, dt * 1000);
      const auto next_velocity = value.velocity * decay;
      // LOCAL-FIT: the recording brackets a near-10 terminal speed, but one
      // flight survives an extra tick; its exact landing phase is unresolved.
      if (next_velocity.length() <= petal_behavior(value.petal).param("settleSpeed", 10)) {
        // The ground descriptor uses the previous flying-petal position.
        landed_webs.push_back(entity);
      } else {
        value.previous_position = body->position;
        body->position += value.velocity * (0.125 * (1 - decay));
        value.velocity = next_velocity;
      }
      continue;
    }
    if (value.kind != EntityKind::projectile || !body || !body->alive) {
      continue;
    }
    if (value.projectile_attached) {
      const auto* source = store_.find(value.projectile_source);
      if (!source || !source->alive) {
        expired.push_back(entity);
        continue;
      }
      if (const auto* owner = profile(value.projectile_source);
          owner && owner->mob == Mob::hornet) {
        if (value.projectile_age > 0) {
          value.projectile_offset = {-owner->radius * 47.0 / 30.0, 0};
        }
        value.projectile_age += dt;
      }
      const double angle = std::atan2(source->facing.y, source->facing.x);
      const double cosine = std::cos(angle), sine = std::sin(angle);
      const auto offset = value.projectile_offset;
      value.previous_position = body->position;
      body->position = source->position + core::Vec2{offset.x * cosine - offset.y * sine,
                                                   offset.x * sine + offset.y * cosine};
      body->facing = core::normalized_or(body->position - source->position, {1, 0}, 1e-9);
      continue;  // The finite attached seeds start their TTL only on release.
    }
    if (!value.owner_life.valid() && !value.hostile) {
      continue;  // display fixture
    }
    if (value.native_projectile_type == 2 || value.native_projectile_type == 3) {
      // Release is observed at this step's time; the three-second TTL starts
      // there even though the launch interval already advances its position.
      if (value.projectile_age > 0) value.lifetime -= dt;
      value.projectile_age += dt;
    } else {
      value.lifetime -= dt;
    }
    if (value.homing) {
      const auto target =
          value.owner.valid() ? std::optional<core::EntityId>{} : std::optional<core::EntityId>{};
      (void)target;
      const sim::Body* best{};
      double best_distance = value.effect_radius > 0 ? value.effect_radius : 500;
      for (const auto& other : store_.snapshot()) {
        const auto* other_profile = profile(other.id);
        if (!other_profile || other.id == entity || !other.alive) {
          continue;
        }
        const bool candidate = value.hostile ? is_friendly_target_body(*other_profile)
                                             : is_hostile_mob_body(*other_profile);
        if (!candidate) {
          continue;
        }
        const double distance = (other.position - body->position).length();
        if (distance < best_distance) {
          best = store_.find(other.id);
          best_distance = distance;
        }
      }
      if (best) {
        const auto desired = core::normalized_or(best->position - body->position,
                                                 {value.velocity.x, value.velocity.y}, 1e-9);
        const double speed = value.velocity.length();
        value.velocity = desired * speed;
      }
    }
    value.previous_position = body->position;
    if (value.projectile_curve_amplitude > 0 && value.projectile_heading.squared_length() > 0) {
      const double angle = value.projectile_curve_amplitude *
          std::sin(value.projectile_curve_frequency * (value.projectile_age + dt * 0.5));
      const double speed = value.velocity.length();
      value.velocity = core::Vec2{
          value.projectile_heading.x * std::cos(angle) - value.projectile_heading.y * std::sin(angle),
          value.projectile_heading.x * std::sin(angle) + value.projectile_heading.y * std::cos(angle)} * speed;
      value.projectile_age += dt;
      body->facing = core::normalized_or(value.velocity, body->facing, 1e-9);
    }
    if (value.projectile_speed_response > 0 && value.projectile_cruise_speed > 0) {
      const double response = value.projectile_speed_response;
      const double speed = value.velocity.length();
      const auto heading = core::normalized_or(value.velocity, body->facing, 1e-9);
      const double cruise = value.projectile_cruise_speed;
      const bool hornet = value.native_projectile_type == 2;
      const double decay = hornet ? std::pow(0.992, dt * 1000) : std::exp(-response * dt);
      // Garden-3 independently resolves the native .992/ms retention and
      // 125ms travel kernel for Hornet's 1400-unit launch boost.
      const double travel = hornet ? 0.125 * (1 - decay) : (1 - decay) / response;
      body->position += heading * (cruise * dt + (speed - cruise) * travel);
      value.velocity = heading * (cruise + (speed - cruise) * decay);
    } else {
      body->position += value.velocity * dt;
    }
    if (value.lifetime <= 0) {
      record("projectile-expired", entity, body->life, body->position, 0, "lifetime");
      expired.push_back(entity);
    }
  }
  for (const auto entity : expired) {
    erase_entity(entity);
  }
  for (const auto entity : landed_webs) {
    break_petal(entity, "web-landed");
  }
}

bool WorldInstance::spawn_lightning(core::EntityId source, core::AccountId owner, core::LifeId life,
                                    core::Vec2 position, double damage, int bounces, double radius,
                                    double shock_seconds, core::EntityId first_target) {
  std::set<core::EntityId> hit;
  if (source.valid()) {
    hit.insert(source);
  }
  auto origin = position;
  const auto* source_profile = profile(source);
  const bool battery = source_profile && source_profile->petal == Petal::battery;
  const double bounce_range = battery ? petal_behavior(Petal::battery).param("chainRange", 300)
                                      : radius;
  auto visual_origin = !battery && store_.find(source) ? store_.find(source)->position : position;
  core::EntityId last = source;
  bool discharged = false;
  for (int index = 0; index < bounces; ++index) {
    core::EntityId best{};
    // Battery's first search measures flower-center to target-edge. Following
    // jumps measure edge to edge, and choose the nearest edge rather than center.
    const auto* previous = index > 0 ? profile(last) : nullptr;
    const double origin_radius = battery && previous ? previous->radius : 0;
    double best_distance = index == 0 ? radius : bounce_range;
    store_.for_each([&](const sim::Body& body) {
      const auto offset = body.position - origin;
      if (!body.alive || hit.contains(body.id)) {
        return;
      }
      const auto* target = profile(body.id);
      if (!target) {
        return;
      }
      const bool missile = target->kind == EntityKind::projectile || target->native_projectile_type;
      const bool candidate = owner.valid()
                                 ? is_hostile_mob_body(*target) || (missile && target->hostile)
                                 : (is_friendly_target_body(*target) ||
                                    (missile && target->owner.valid()));
      if (!candidate || target->health <= 0 ||
          (target->kind == EntityKind::mob &&
           behavior(target->mob).mechanic("immuneMobEffects", 0) != 0)) {
        return;
      }
      const double padding = battery ? origin_radius + target->radius : 0;
      if (std::abs(offset.x) > best_distance + padding ||
          std::abs(offset.y) > best_distance + padding) return;
      const double distance = offset.length() - padding;
      if (distance <= best_distance) {
        best = body.id;
        best_distance = distance;
      }
    });
    if (index == 0 && first_target.valid()) {
      const auto* first = store_.find(first_target);
      const auto* target = profile(first_target);
      if (first && first->alive && target && target->health > 0 &&
          !(target->kind == EntityKind::mob &&
            behavior(target->mob).mechanic("immuneMobEffects", 0) != 0) &&
          (owner.valid() ? is_hostile_mob_body(*target) : is_friendly_target_body(*target))) {
        best = first_target;
      }
    }
    if (!best.valid()) {
      break;
    }
    hit.insert(best);
    discharged = true;
    const auto* body = store_.find(best);
    auto* target = profile(best);
    const bool missile = target->kind == EntityKind::projectile || target->native_projectile_type;
    if (!missile) {
      DamageEvent event;
      event.target = best;
      event.attacker = source;
      event.owner = owner;
      event.attacker_life = life;
      event.amount = -damage;
      event.kind = DamageKind::lightning;
      event.cause = "lightning";
      apply_damage(event);
      if (shock_seconds > 0) {
        if (auto* head = profile(target->health_owner)) target = head;
        target->status.shock_until = std::max(target->status.shock_until, elapsed_ + shock_seconds);
        target->knockback = {};
        target->velocity = {};
      }
    }
    record("lightning-arc", best, body->life, body->position, missile ? 0 : damage,
           "chain", last, owner, life);
    events_.back().source_position = visual_origin;
    origin = body->position;
    visual_origin = body->position;
    last = best;
  }
  return discharged;
}

core::EntityId WorldInstance::spawn_effect_petal(Petal kind, Rarity rarity, std::string name,
                                                 core::Vec2 position, double radius,
                                                 core::Vec2 velocity, double lifetime,
                                                 core::LifeId owner_life, core::AccountId owner) {
  const auto entity = spawn_entity(EntityKind::projectile, std::move(name), position, radius,
                                   radius > 0 ? 1 : 1, owner, owner_life);
  auto& value = profiles_.at(entity);
  value.petal = kind;
  value.rarity = rarity;
  value.velocity = velocity;
  value.lifetime = lifetime;
  value.previous_position = position;
  value.hostile = !owner.valid();
  return entity;
}

core::EntityId WorldInstance::spawn_ground_petal(Petal kind, Rarity rarity, core::Vec2 position,
                                                 double radius, double lifetime, double damage,
                                                 core::LifeId owner_life) {
  if (store_.size() >= maximum_entities) {
    return {};
  }
  const auto& definition = petal_definition(kind);
  const auto entity =
      spawn_entity(EntityKind::petal, definition.name, position, radius, 1, {}, owner_life);
  auto& value = profiles_.at(entity);
  value.petal = definition.kind;
  value.rarity = rarity;
  value.damage = damage;
  value.lifetime = lifetime > 0 ? elapsed_ + lifetime : 0;
  value.orbit = false;
  value.effect_radius = radius;
  value.native_web = kind == Petal::web || kind == Petal::electric_web;
  if (const auto* owner = players_.find_life(owner_life)) {
    value.owner = owner->account;
    if (value.native_web) value.projectile_source = owner->body;
  }
  if (kind == Petal::pollen) {
    if (const auto* rules = definition_for_rarity(kind, rarity)) {
      value.max_health = rules->health.value_or(1);
      value.health = value.max_health;
    }
  }
  record("ground-petal", entity, {}, position, radius, std::string(petal_sid(kind)));
  return entity;
}

void WorldInstance::refresh_web_slow() {
  for (auto& [entity, value] : profiles_) {
    (void)entity;
    value.status.web_slow_factor = 1;
    value.status.web_slow_electric = false;
  }
  bool indexed = false;
  std::vector<std::size_t> candidates;
  for (const auto& [entity, web] : profiles_) {
    // Lifetime expiry is settled after movement in update_ground_petals. The
    // recording's expiry frame still contains the final slowed interval;
    // its next movement frame accelerates without a residual Web timer.
    if (!web.native_web || web.health <= 0 || web.lifetime <= 0) continue;
    const auto* body = store_.find(entity);
    if (!body || !body->alive) continue;
    if (!indexed) {
      rebuild_index(false);
      indexed = true;
    }
    const double radius = std::max(web.effect_radius, web.radius);
    entity_index_.query(core::aabb_around(body->position, radius), candidates);
    for (const auto slot : candidates) {
      const auto* other = store_.find_slot(slot);
      if (!other || !other->alive) continue;
      auto* target = profile(other->id);
      if (!target || target->health <= 0 ||
          (other->position - body->position).length() > radius + target->radius) continue;
      if (auto* head = profile(target->health_owner)) target = head;
      if (target->kind != EntityKind::mob && target->kind != EntityKind::player) continue;
      if (web.hostile ? !is_friendly_body(*target) : !is_hostile_mob_body(*target)) continue;
      if (target->kind == EntityKind::mob) {
        const auto& rules = behavior(target->mob);
        if (rules.mechanic("immuneMobEffects", 0) != 0 || rules.defends(MobDefenseKind::immune_web))
          continue;
      }
      const bool electric = web.petal == Petal::electric_web;
      const double factor = web_slow_factor(web.rarity, target->rarity, electric, web.hostile);
      if (factor < target->status.web_slow_factor) {
        target->status.web_slow_factor = factor;
        target->status.web_slow_rarity = web.rarity;
        target->status.web_slow_electric = electric;
      }
    }
  }
  for (auto& [entity, value] : profiles_) {
    (void)entity;
    if (const auto* head = profile(value.health_owner)) {
      value.status.web_slow_factor = head->status.web_slow_factor;
      value.status.web_slow_rarity = head->status.web_slow_rarity;
      value.status.web_slow_electric = head->status.web_slow_electric;
    }
  }
}

void WorldInstance::update_ground_petals(double dt) {
  std::vector<core::EntityId> expired;
  std::vector<std::size_t> candidates;
  std::map<std::tuple<core::EntityId, core::LifeId, core::EntityId>, DamageEvent> electric_damage;
  bool indexed = false;
  for (auto& [entity, value] : profiles_) {
    if (value.kind != EntityKind::petal || value.orbit) {
      continue;
    }
    auto* body = store_.find(entity);
    if (!body) {
      continue;
    }
    if (value.lifetime > 0 && elapsed_ >= value.lifetime) {
      record("ground-petal-expired", entity, {}, body->position, 0, "lifetime");
      expired.push_back(entity);
      continue;
    }
    const auto& behavior_value = petal_behavior(value.petal);
    const auto ability = behavior_value.ability;
    if (value.lifetime <= 0 || !behavior_value.defined || (ability != PetalAbility::web &&
                                    ability != PetalAbility::poison)) {
      continue;
    }
    const double radius = std::max(value.effect_radius, value.radius);
    const auto apply_effect = [&](const sim::Body& other) {
      if (other.id == entity || !other.alive) {
        return;
      }
      auto* target = profile(other.id);
      if (!target || (other.position - body->position).length() > radius + target->radius) {
        return;
      }
      if (auto* head = profile(target->health_owner)) target = head;
      if (target->kind != EntityKind::mob && target->kind != EntityKind::player) return;
      if (value.hostile ? !is_friendly_body(*target) : !is_hostile_mob_body(*target)) return;
      if (target->kind == EntityKind::mob) {
        if (behavior(target->mob).mechanic("immuneMobEffects", 0) != 0) return;
        const auto found = mob_brains_.find(other.id);
        if (found != mob_brains_.end() && found->second.behavior &&
            found->second.behavior->defends(MobDefenseKind::immune_web)) {
          return;
        }
      }
      if (ability == PetalAbility::web) {
        if (target->kind != EntityKind::mob && target->kind != EntityKind::player) {
          return;
        }
        if (value.petal == Petal::electric_web && value.damage > 0) {
          DamageEvent event;
          event.target = other.id;
          event.attacker = entity;
          event.owner = value.owner;
          event.attacker_life = value.owner_life;
          event.amount = -value.damage * dt;
          event.kind = DamageKind::lightning;
          event.cause = "electric-web";
          event.interval_seconds = dt;
          const auto key = std::tuple{other.id, value.owner_life,
              value.owner_life.valid() ? core::EntityId{} : entity};
          auto [entry, inserted] = electric_damage.try_emplace(key, event);
          if (!inserted && event.amount < entry->second.amount) entry->second = event;
        }
      } else {
        DamageEvent event;
        event.target = other.id;
        event.attacker = entity;
        event.owner = value.owner;
        event.attacker_life = value.owner_life;
        event.amount = -value.damage * dt;
        event.interval_seconds = dt;
        event.kind = ability == PetalAbility::poison ? DamageKind::poison : DamageKind::radiation;
        event.cause = value.hostile                 ? "mob-pollen"
                      : ability == PetalAbility::poison ? "pollen-poison"
                                                        : "radiation";
        apply_damage(event);
      }
    };
    const auto area = core::aabb_around(body->position, radius);
    if (area.valid() && area.intersects(entity_index_.bounds())) {
      if (!indexed) {
        rebuild_index(false);
        indexed = true;
      }
      entity_index_.query(area, candidates);
      for (const auto candidate : candidates) {
        if (const auto* other = store_.find_slot(candidate)) {
          apply_effect(*other);
        }
      }
    } else {
      store_.for_each(apply_effect);
    }
  }
  for (const auto& [key, event] : electric_damage) {
    (void)key;
    apply_damage(event);
  }
  for (const auto entity : expired) {
    erase_entity(entity);
  }
}

void WorldInstance::trigger_web_contact(core::EntityId entity, EntityProfile& web,
                                        EntityProfile& other) {
  (void)entity;
  (void)web;
  (void)other;
}

void WorldInstance::trigger_lightning_petal(core::EntityId entity, EntityProfile& petal,
                                            EntityProfile& target) {
  const auto& behavior_value = petal_behavior(petal.petal);
  const int bounces = static_cast<int>(behavior_value.param("bounces", 3));
  const double damage = behavior_value.param("lightningDamage", petal.damage);
  spawn_lightning(entity, petal.owner, petal.owner_life, target.previous_position, damage,
                  std::max(1, bounces), 260, 0.4);
}

void WorldInstance::explode_petal(core::EntityId entity, EntityProfile& petal,
                                  core::Vec2 position) {
  const auto& behavior_value = petal_behavior(petal.petal);
  const int count = std::max(1, static_cast<int>(behavior_value.param("children", 3)));
  const double speed = behavior_value.param("childSpeed", 380);
  const double damage = behavior_value.param("childDamage", petal.damage);
  const double spread = behavior_value.param("childSpread", tau / static_cast<double>(count));
  const double base = std::atan2(petal.velocity.y, petal.velocity.x);
  for (int index = 0; index < count; ++index) {
    const double angle = base + spread * static_cast<double>(index);
    const core::Vec2 direction{std::cos(angle), std::sin(angle)};
    const auto child = spawn_effect_petal(petal.petal, petal.rarity, petal.name, position, 8,
                                          direction * speed, 1.2, petal.owner_life, petal.owner);
    auto& child_profile = profiles_.at(child);
    child_profile.damage = damage;
    child_profile.chain_bounces = static_cast<int>(behavior_value.param("childChain", 0));
  }
  record("petal-explode", entity, petal.owner_life, position, count, "explode");
}

void WorldInstance::resolve_contacts(double dt) {
  std::vector<std::size_t> candidates;
  std::vector<core::EntityId> spent_projectiles;
  std::vector<core::EntityId> broken_petals;
  std::vector<core::EntityId> lightning_hits;
  bool indexed = false;

  for (auto& [entity, value] : profiles_) {
    auto* first_profile = &value;
    const bool orbiting_petal = first_profile->kind == EntityKind::petal &&
                               (first_profile->orbit || first_profile->web_flight);
    const bool ground_pollen = first_profile->kind == EntityKind::petal &&
                               !first_profile->orbit && first_profile->petal == Petal::pollen &&
                               first_profile->lifetime > elapsed_;
    const bool ground_honey = first_profile->kind == EntityKind::petal &&
                              !first_profile->orbit && first_profile->petal == Petal::honey;
    const bool ground_uranium = first_profile->kind == EntityKind::petal &&
                                !first_profile->orbit && first_profile->petal == Petal::uranium &&
                                first_profile->lifetime > elapsed_;
    const bool projectile = first_profile->kind == EntityKind::projectile;
    const bool player = first_profile->kind == EntityKind::player;
    const bool summon = first_profile->kind == EntityKind::mob && first_profile->owner.valid();
    if (!orbiting_petal && !ground_pollen && !ground_honey && !ground_uranium &&
        !projectile && !player && !summon) {
      continue;
    }
    const auto* first = store_.find(entity);
    if (!first || !first->alive) {
      continue;
    }
    if (first_profile->petal == Petal::glass) {
      std::erase_if(first_profile->contact_cooldowns,
                    [&](const auto& pair) { return pair.second <= elapsed_; });
    }
    if (projectile && (first_profile->projectile_attached ||
                       (!first_profile->owner.valid() && !first_profile->hostile))) {
      continue;
    }
    const bool hostile_projectile = projectile && first_profile->hostile;
    if (projectile && first_profile->lifetime <= 0) {
      continue;
    }

    if ((player &&
         (first_profile->status.burrow_until > elapsed_ || map_->shortcut(first->position))) ||
        mob_underground(entity)) {
      continue;
    }
    const auto previous = first_profile->previous_position;
    const double envelope = first_profile->radius + combat_rules_.mob_speed + mob_radius;
    const core::Aabb broad{std::min(previous.x, first->position.x) - envelope,
                           std::min(previous.y, first->position.y) - envelope,
                           std::max(previous.x, first->position.x) + envelope,
                           std::max(previous.y, first->position.y) + envelope};
    if (!indexed) {
      rebuild_index(false);
      indexed = true;
    }
    entity_index_.query(broad, candidates);
    if (projectile) {
      std::stable_sort(candidates.begin(), candidates.end(), [&](auto left, auto right) {
        const auto* left_body = store_.find_slot(left);
        const auto* right_body = store_.find_slot(right);
        return segment_fraction(previous, first->position, left_body->position) <
               segment_fraction(previous, first->position, right_body->position);
      });
    }
    for (const auto candidate : candidates) {
      const auto* second = store_.find_slot(candidate);
      if (!second || !second->alive || second->id == entity) {
        continue;
      }
      const auto target = second->id;
      const auto* second_profile = profile(target);
      if (!second_profile) {
        continue;
      }
      if (second_profile->kind == EntityKind::drop) {
        continue;
      }
      if (second_profile->kind == EntityKind::player &&
          (second_profile->status.burrow_until > elapsed_ || map_->shortcut(second->position)))
        continue;
      if (mob_underground(target)) {
        continue;
      }

      bool valid_target{};
      if (ground_pollen || ground_honey || ground_uranium) {
        valid_target = first_profile->hostile
                           ? is_friendly_target_body(*second_profile)
                           : is_hostile_mob_body(*second_profile) ||
                                 (second_profile->kind == EntityKind::projectile && second_profile->hostile);
      } else if (hostile_projectile) {
        valid_target = is_friendly_target_body(*second_profile) &&
                       !(second_profile->kind == EntityKind::petal && !second_profile->orbit &&
                         !second_profile->web_flight) &&
                       second_profile->kind != EntityKind::projectile;
        if (second_profile->kind == EntityKind::player) {
          valid_target = true;
        }
      } else if (first_profile->owner.valid() || player || orbiting_petal) {
        // Mounted seeds/missiles have their own HP, just like released shots.
        // Keeping them out of the attacking-projectile pass must not exclude
        // them from ordinary flower, petal and interceptor damage.
        valid_target = is_hostile_mob_body(*second_profile) ||
                       (second_profile->kind == EntityKind::projectile && second_profile->hostile &&
                        second_profile->health > 0 && !second_profile->native_web);
        if (summon && valid_target && second_profile->mob != Mob::none) {
          const auto allegiance = catalog_->mob_behavior(second_profile->mob).aggro;
          valid_target = allegiance != MobAggro::ally && allegiance != MobAggro::npc;
        }
      }
      if (!valid_target) {
        continue;
      }
      if (first_profile->petal == Petal::glass &&
          first_profile->contact_cooldowns.contains(target)) continue;
      if (first_profile->ignore.valid() && first_profile->ignore == target) {
        continue;
      }
      if (!swept_overlap(previous, first->position, second_profile->previous_position,
                         second->position, first_profile->radius + second_profile->radius)) {
        continue;
      }

      const auto cause = projectile       ? "projectile-contact"
                         : orbiting_petal || ground_pollen || ground_honey || ground_uranium
                             ? "petal-contact"
                                          : "body-contact";
      const auto source_life = first_profile->owner_life.valid() ? first_profile->owner_life
                                                               : first->life;
      record("collision", second->id, second->life, second->position, 0, cause, first->id,
             first_profile->owner, source_life);
      if (orbiting_petal && first_profile->petal == Petal::lightning) {
        spawn_lightning(first->id, first_profile->owner, source_life, second->position,
                        first_profile->chain_damage, first_profile->chain_bounces, 260, 0.3);
        broken_petals.push_back(first->id);
        break;
      }
      if (first_profile->petal == Petal::glass) {
        first_profile->contact_cooldowns[target] = elapsed_ + 1;
      }
      DamageEvent hit;
      hit.target = second->id;
      hit.attacker = first->id;
      hit.owner = first_profile->owner;
      hit.attacker_life = source_life;
      double damage = first_profile->damage;
      if (first_profile->petal == Petal::triangle) {
        if (const auto* rules = definition_for_rarity(Petal::triangle, first_profile->rarity)) {
          const auto attr = [&](const char* key, double fallback) {
            const auto row = rules->attributes.find(key);
            return row == rules->attributes.end() ? fallback : row->second;
          };
          const auto boost_rarity = static_cast<std::uint32_t>(attr(
              "triangle_boost_rarity_index", client_rarity(first_profile->rarity)));
          int count = 0;
          for (const auto& slot : petal_slots_) {
            if (slot.owner_life == source_life && petal_enabled(slot) &&
                slot.kind == Petal::triangle &&
                slot.copy_index == 0 && client_rarity(slot.rarity) == boost_rarity) ++count;
          }
          if (client_rarity(first_profile->rarity) == boost_rarity) count = std::max(0, count - 1);
          damage = attr("triangle_base_damage", first_profile->damage) +
                   attr("triangle_bonus_damage", 0) * count;
        }
      }
      // Petal-Attraction-2 slot durability supports ten exchanges per contact
      // tick (Corn 145800 HP versus Dummy 810 damage); the current Multihitting
      // wiki also states the ten-hit limit. See petal-attraction2.md.
      // Glass retains its explicit per-target cooldown; flying projectiles
      // and ground effects retain their own contact/lifetime rules.
      const bool multihit = orbiting_petal && first_profile->petal != Petal::glass &&
                            second_profile->kind == EntityKind::mob;
      hit.amount = multihit ? -damage : -contact_damage(*first_profile, damage);
      if (multihit) {
        hit.contact_petal = first->id;
        hit.contact_mob = second->id;
      }
      hit.kind = DamageKind::physical;
      hit.cause = cause;
      hit.slow_factor = first_profile->slow_on_hit;
      hit.slow_seconds = first_profile->slow_seconds;
      hit.slow_electric = first_profile->slow_electric;
      hit.slow_rarity = first_profile->rarity;
      hit.armor_debuff = first_profile->armor_debuff_on_hit;
      hit.armor_debuff_seconds = first_profile->armor_debuff_seconds;
      hit.armor_debuff_stacks = first_profile->armor_debuff_stacks;
      hit.heal_reduction = first_profile->heal_reduction_on_hit;
      hit.heal_reduction_seconds = first_profile->heal_reduction_seconds;
      hit.poison_dps = first_profile->poison_on_hit;
      hit.poison_seconds = first_profile->poison_seconds;
      hit.poison_mob = first_profile->mob;
      if (const auto* source = profile(first_profile->projectile_source); source) {
        hit.poison_mob = source->mob;
      }
      if (player) {
        const auto talents = talent_stats(first_profile->owner);
        hit.poison_dps = std::max(hit.poison_dps, first_profile->damage * talents.body_poison);
        if (talents.body_poison > 0) hit.poison_seconds = talents.body_poison_seconds;
      }
      if (!multihit && first_profile->petal == Petal::dice && first_profile->owner_life.valid()) {
        const double chance = std::clamp(0.05 + 0.04 * player_stats(first_profile->owner_life).luck, 0.0, 1.0);
        if (rng_.unit(core::RngStream::effects) < chance) {
          hit.amount *= 35;
          record("dice-critical", first->id, first->life, first->position, -hit.amount, "luck");
        }
      }
      hit.chain = first_profile->chain_bounces;
      hit.chain_damage = first_profile->chain_damage;
      hit.knockback = first_profile->knockback_amount;
      if (first_profile->chain_bounces > 0) {
        lightning_hits.push_back(second->id);
      }

      DamageEvent retaliation;
      if (!projectile) {
        if (second_profile->kind == EntityKind::mob ||
            (ground_pollen && second_profile->damage > 0)) {
          retaliation.target = first->id;
          retaliation.attacker = second->id;
          retaliation.attacker_life = second->life;
          retaliation.amount = -second_profile->damage;
          retaliation.kind = second_profile->mob == Mob::jellyfish
                                 ? DamageKind::lightning : DamageKind::physical;
          retaliation.cause = "mob-contact";
          retaliation.poison_dps = second_profile->poison_on_hit;
          retaliation.poison_seconds = second_profile->poison_seconds;
          retaliation.poison_mob = second_profile->mob;
          if (multihit) {
            retaliation.contact_petal = first->id;
            retaliation.contact_mob = second->id;
          }
          if ((player || summon) && (second_profile->mob == Mob::firefly ||
                                     second_profile->mob == Mob::firefly_magic)) {
            auto brain = mob_brains_.find(second->id);
            if (brain != mob_brains_.end() && elapsed_ + 1e-9 >= brain->second.lightning_timer) {
              const auto& rules = mob_definition(second_profile->mob).rarities[second_profile->rarity];
              if (rules && rules->attributes.contains("lightning")) {
                const int bounces = rules->attributes.contains("bounces")
                    ? static_cast<int>(rules->attributes.at("bounces")) : 5;
                spawn_lightning(second->id, second_profile->owner, second->life,
                    second->position, rules->attributes.at("lightning"), bounces,
                    brain->second.behavior->mechanic("lightningChainRadius", 360), 0.35, first->id);
                // Repeated-contact cooldown is not exposed by the capture/wiki.
                brain->second.lightning_timer = elapsed_ +
                    brain->second.behavior->mechanic("lightningContactInterval", 1);
              }
            }
          }
        }
      }
      for (int repeat = 0; repeat < (multihit ? 10 : 1); ++repeat) {
        apply_damage(hit);
        if (retaliation.target.valid()) apply_damage(retaliation);
      }
      if (projectile) {
        spent_projectiles.push_back(first->id);
        if (first_profile->chain_bounces > 0) {
          lightning_hits.push_back(second->id);
        }
        break;
      }
    }
  }
  resolve_body_collisions(dt);
  for (const auto entity : spent_projectiles) {
    auto* body = store_.find(entity);
    auto* value = profile(entity);
    if (body) {
      record("projectile-hit", entity, body->life, body->position, 0, "projectile-contact");
      if (value && value->chain_bounces > 0) {
        // Chain lightning travels from the impact.
        // The hit target already queued its own damage above.
      }
    }
    erase_entity(entity);
  }
  for (const auto entity : broken_petals) {
    break_petal(entity, "lightning-contact");
  }
  (void)lightning_hits;
}

void WorldInstance::apply_petal_on_hit(core::LifeId life, core::EntityId attacker) {
  if (petals_disabled(life)) return;
  for (auto& slot : petal_slots_) {
    if (slot.owner_life != life || slot.kind != Petal::battery || !petal_enabled(slot) ||
        slot.charges <= 0 || !profile(slot.entity)) {
      continue;
    }
    const auto& behavior_value = petal_behavior(slot.kind);
    if (!behavior_value.defined) {
      continue;
    }
    if (behavior_value.ability == PetalAbility::lightning &&
        behavior_value.activation == PetalActivation::on_hit) {
      const auto* player = players_.find_life(life);
      const auto* owner = player ? store_.find(player->body) : nullptr;
      if (!player || !owner) {
        continue;
      }
      double damage = slot.damage;
      int bounces = 3;
      if (const auto* rules = definition_for_rarity(slot.kind, slot.rarity); rules != nullptr) {
        if (const auto found = rules->attributes.find("lightning");
            found != rules->attributes.end()) {
          damage = found->second;
        }
        if (const auto found = rules->attributes.find("bounces");
            found != rules->attributes.end()) {
          bounces = static_cast<int>(found->second);
        }
      }
      if (spawn_lightning(slot.entity, player->account, life, owner->position, damage,
                          std::max(1, bounces), behavior_value.param("range", 600),
                          // Captured survivors keep moving on the next tick.
                          // A fixed AI stun and erased inertia contradict those
                          // traces; any instantaneous input change is unresolved.
                          0)) {
        --slot.charges;
        // Resolve this discharge before the next Battery chooses a target.
        // The recording preserves the charges of later slots once the earlier
        // chain has killed every enemy in the initial search radius.
        apply_health_changes();
        if (slot.charges == 0) break_petal(slot.entity, "battery-charges");
      }
    }
  }
  (void)attacker;
}

void WorldInstance::apply_petal_on_death(core::LifeId life) {
  if (petals_disabled(life)) return;
  for (const auto& slot : petal_slots_) {
    if (slot.owner_life != life || slot.kind == Petal::none || !petal_enabled(slot)) {
      continue;
    }
    const auto& behavior_value = petal_behavior(slot.kind);
    if (!behavior_value.defined) {
      continue;
    }
    if (behavior_value.ability != PetalAbility::revive &&
        behavior_value.ability != PetalAbility::undead) {
      continue;
    }
    if (behavior_value.activation != PetalActivation::on_death &&
        behavior_value.activation != PetalActivation::passive) {
      continue;
    }
    record("petal-on-death", slot.entity, life, {}, 0, std::string(petal_sid(slot.kind)));
    break;
  }
}

void WorldInstance::apply_health_changes() {
  std::vector<DamageEvent> changes;
  changes.swap(pending_health_);
  for (auto& change : changes) {
    if (const auto* segment = profile(change.target); segment && segment->health_owner.valid()) {
      change.target = segment->health_owner;
    }
  }
  // Ordinary effects keep their established deterministic order. Contact
  // exchanges follow in discovery order, with each retaliation preceding the
  // next outgoing hit. Sorting them by victim would apply all ten hits at
  // full durability and let dead participants keep attacking.
  const auto contact_begin = std::stable_partition(changes.begin(), changes.end(),
      [](const auto& change) { return !change.contact_petal.valid(); });
  std::stable_sort(changes.begin(), contact_begin,
                   [](const auto& left, const auto& right) {
                     if (left.target != right.target) {
                       return left.target < right.target;
                     }
                     if (left.attacker != right.attacker) {
                       return left.attacker < right.attacker;
                     }
                     return left.amount < right.amount;
                   });
  std::vector<DamageEvent> followups;
  // Different poison sources in the same interval share each Lotus's finite
  // DPS budget. Cotton and Lotus are visited in active-loadout order below.
  std::map<std::tuple<core::EntityId, std::size_t, double>, double> lotus_budgets;
  bool contact_exchange_active = false;
  for (auto change : changes) {
    if (change.contact_petal.valid()) {
      const auto* petal = profile(change.contact_petal);
      const auto* mob = profile(change.contact_mob);
      if (mob && mob->health_owner.valid()) mob = profile(mob->health_owner);
      if (change.attacker == change.contact_petal) {
        contact_exchange_active = petal && petal->health > 0 && mob && mob->health > 0;
        if (!contact_exchange_active) continue;
        change.amount = -contact_damage(*petal, -change.amount);
        if (petal->petal == Petal::dice && petal->owner_life.valid()) {
          const double chance = std::clamp(
              0.05 + 0.04 * player_stats(petal->owner_life).luck, 0.0, 1.0);
          if (rng_.unit(core::RngStream::effects) < chance) {
            change.amount *= 35;
            record("dice-critical", change.attacker, petal->owner_life,
                   store_.find(change.attacker)->position, -change.amount, "luck");
          }
        }
      } else if (!contact_exchange_active || !petal || petal->health <= 0 || !mob) {
        continue;
      }
    }
    auto* target = store_.find(change.target);
    auto* value = profile(change.target);
    if (!target || !target->alive || !value || !std::isfinite(change.amount)) {
      continue;
    }
    if (change.amount < 0 && value->kind == EntityKind::petal) {
      const auto* rules = definition_for_rarity(value->petal, value->rarity);
      if (rules && !rules->health) continue;
    }

    // Respawn protection blocks all damage from anyone.
    if (value->kind == EntityKind::player && change.amount < 0 &&
        elapsed_ + 1e-9 < value->status.invulnerable_until) {
      record("damage-blocked", target->id, target->life, target->position, 0, "respawn-protection",
             change.attacker, change.owner, change.attacker_life);
      continue;
    }
    if (value->kind == EntityKind::player && change.amount < 0 &&
        ((value->status.burrow_until > elapsed_ && change.cause != "sponge-destroyed" &&
          change.cause != "sponge-repayment") || map_->shortcut(target->position))) continue;
    double damage_multiplier = 1;
    if (value->kind == EntityKind::mob) {
      if (value->mob == Mob::fire_ant_burrow && change.amount <= 0) {
        record("damage-blocked", target->id, target->life, target->position, 0,
               "fire-ant-swarm", change.attacker, change.owner, change.attacker_life);
        continue;
      }
      // Read the catalog directly: effects can arrive before the first AI tick.
      if (catalog_ && change.amount <= 0 &&
          behavior(value->mob).mechanic("invulnerable", 0) != 0) {
        record("damage-blocked", target->id, target->life, target->position, 0,
               "invulnerable", change.attacker, change.owner, change.attacker_life);
        continue;
      }
      const auto brain = mob_brains_.find(target->id);
      if (brain != mob_brains_.end() && brain->second.underground && change.amount < 0 &&
          change.kind != DamageKind::poison && change.kind != DamageKind::radiation) continue;
      if (brain != mob_brains_.end() && brain->second.behavior) {
        const auto& defense = *brain->second.behavior;
        if (defense.defends(MobDefenseKind::immune_poison) && change.kind == DamageKind::poison) {
          record("damage-blocked", target->id, target->life, target->position, 0, "immune-poison",
                 change.attacker, change.owner, change.attacker_life);
          continue;
        }
        if (defense.defends(MobDefenseKind::immune_lightning) &&
            change.kind == DamageKind::lightning) {
          record("damage-blocked", target->id, target->life, target->position, 0,
                 "immune-lightning", change.attacker, change.owner, change.attacker_life);
          continue;
        }
        if (defense.defends(MobDefenseKind::damage_mitigation)) {
          auto& state = brain->second;
          const auto& rarity_rules = mob_definition(value->mob).rarities[value->rarity];
          const auto attribute = [&](std::string_view key, double fallback) {
            if (rarity_rules) {
              const auto found = rarity_rules->attributes.find(std::string(key));
              if (found != rarity_rules->attributes.end()) return found->second;
            }
            return fallback;
          };
          const int maximum = std::max(0, static_cast<int>(
              attribute("charges", defense.mechanic("charges", 3.0))));
          const double interval = std::max(0.001,
              attribute("interval", defense.mechanic("chargeReloadSeconds", 1.0)));
          if (!state.mitigation_initialized) {
            state.mitigation_initialized = true;
            state.mitigation_charges = maximum;
          } else if (state.mitigation_charges < maximum &&
                     elapsed_ + 1e-9 >= state.mitigation_timer) {
            const int due = 1 + static_cast<int>(
                std::floor((elapsed_ - state.mitigation_timer + 1e-9) / interval));
            state.mitigation_charges = std::min(maximum, state.mitigation_charges + due);
            state.mitigation_timer += due * interval;
          }
          if (state.mitigation_charges > 0 && change.amount < 0) {
            const double keep =
                std::clamp(1.0 + defense.mechanic("mitigationPercent", -98.0) / 100.0, 0.0, 1.0);
            record("damage-mitigated", target->id, target->life, target->position,
                   -change.amount * (1 - keep), "charges", change.attacker, change.owner,
                   change.attacker_life);
            if (state.mitigation_charges == maximum) {
              state.mitigation_timer = elapsed_ + interval;
            }
            --state.mitigation_charges;
            damage_multiplier = keep;
          }
        }
      }
    }
    // Ghosts are only damageable by flowers that carry ghost vision.
    if (value->kind == EntityKind::mob && value->invisible && change.amount < 0) {
      bool sees = false;
      if (change.owner.valid()) {
        if (const auto* owner = players_.find_account(change.owner)) {
          for (const auto& slot : petal_slots_) {
            if (slot.owner_life != owner->life || !petal_enabled(slot) ||
                petals_disabled(owner->life)) {
              continue;
            }
            if (slot.kind == Petal::goggles) {
              sees = true;
            }
          }
        }
      }
      if (!sees) {
        record("damage-blocked", target->id, target->life, target->position, 0, "invisible",
               change.attacker, change.owner, change.attacker_life);
        continue;
      }
    }
    if (change.amount < 0 && value->evasion > 0 && change.kind == DamageKind::physical) {
      const double roll = rng_.unit(core::RngStream::effects);
      if (roll < value->evasion) {
        record("damage-dodged", target->id, target->life, target->position, 0, "evasion",
               change.attacker, change.owner, change.attacker_life);
        continue;
      }
    }

    if (change.amount > 0) {
      // Healing: reduced by the Dandelion missile debuff, clamped to max health,
      // and the surplus converted to shield by an Amulet-style petal.
      double heal = change.amount;
      if (heal > 0) {
        heal *= std::clamp(1.0 - value->status.heal_reduction, 0.0, 1.0);
      }
      const double before = value->health;
      value->health = std::clamp(before + heal, 0.0, value->max_health);
      const double applied_heal = value->health - before;
      if (applied_heal > 0) {
        record("health-change", target->id, target->life, target->position, applied_heal,
               change.cause, change.attacker, change.owner, change.attacker_life);
      }
      const auto life_stats = stats_.find(target->life);
      if (life_stats != stats_.end() && life_stats->second.shield_conversion > 0) {
        const double overheal = heal - applied_heal;
        if (overheal > 0) {
          const double granted = overheal * life_stats->second.shield_conversion;
          value->status.shield = std::min(value->max_health, value->status.shield + granted);
          value->status.shield_max = std::max(value->status.shield_max, value->status.shield);
          record("shield-grant", target->id, target->life, target->position, granted, "overheal",
                 change.attacker, change.owner, change.attacker_life);
        }
      }
      continue;
    }
    double amount = -change.amount * damage_multiplier;
    const bool sponge_repayment = change.cause == "sponge-repayment" ||
                                  change.cause == "sponge-destroyed";
    TalentEffects source_talents;
    if (const auto* owner = players_.find_life(change.attacker_life)) source_talents = talent_stats(owner->account);
    if (change.kind == DamageKind::poison && change.cause != "poison") amount *= source_talents.poison;
    if (value->kind == EntityKind::player && change.amount < 0) {
      const auto& life_stats = stats_.find(target->life);
      if (life_stats != stats_.end() && life_stats->second.collision_resistance > 0 &&
          (change.cause == "body-contact" || change.cause == "mob-contact")) {
        const double reduced = amount * (1.0 - life_stats->second.collision_resistance);
        record("damage-mitigated", target->id, target->life, target->position, amount - reduced,
               "disc", change.attacker, change.owner, change.attacker_life);
        amount = reduced;
      }
    }
    if (value->kind == EntityKind::player && change.kind == DamageKind::physical &&
        amount > 0 && (change.cause == "mob-contact" || change.cause == "body-contact")) {
      // Body impacts trigger Battery immediately, including damage subsequently
      // deferred by Sponge. Poison, projectiles and Sponge repayments do not.
      apply_petal_on_hit(target->life, change.attacker);
    }
    if (value->kind == EntityKind::player && value->status.undead(elapsed_)) {
      amount *= 0.25;  // Bandage: 75% body damage reduction while undead.
    }
    if (value->kind == EntityKind::player) {
      // Salt reflects a share of incoming mob damage before mitigation.
      for (const auto& slot : petal_slots_) {
        if (slot.owner_life != target->life || slot.kind != Petal::salt ||
            !petal_enabled(slot)) {
          continue;
        }
        if (!slot.entity.valid() || !store_.find(slot.entity)) {
          continue;
        }
        const auto& behavior_value = petal_behavior(slot.kind);
        if (behavior_value.ability != PetalAbility::reflect) {
          continue;
        }
        const auto* attacker = store_.find(change.attacker);
        const auto* attacker_profile = profile(change.attacker);
        if (!attacker || !attacker_profile || attacker_profile->kind != EntityKind::mob) {
          continue;
        }
        const double fraction = behavior_value.param("reflectFraction", 1.0);
        DamageEvent reflect;
        reflect.target = change.attacker;
        reflect.attacker = target->id;
        reflect.owner = target->life.valid() ? change.owner : change.owner;
        reflect.attacker_life = target->life;
        reflect.amount = -amount * fraction;
        reflect.armor_pierce = 1.0;
        reflect.cause = "salt-reflect";
        followups.push_back(reflect);
        record("damage-reflected", target->id, target->life, target->position, amount * fraction,
               "salt", change.attacker, change.owner, change.attacker_life);
      }
      // Sponge defers all eligible damage. It has no health pool of its own;
      // Cotton/Rubber receive the periodic repayments later in the pipeline.
      for (const auto& slot : petal_slots_) {
        if (slot.owner_life != target->life || !petal_enabled(slot)) {
          continue;
        }
        if (slot.kind != Petal::sponge) {
          continue;
        }
        auto* petal_body = store_.find(slot.entity);
        auto* petal_profile_value = profile(slot.entity);
        if (!petal_body || !petal_profile_value || petal_profile_value->health <= 0) {
          continue;
        }
        if (sponge_repayment || change.kind == DamageKind::poison ||
            change.cause == "relic-split" || change.cause == "salt-reflect") continue;
        const auto* rules = definition_for_rarity(slot.kind, slot.rarity);
        const double period = rules && rules->attributes.contains("period")
            ? rules->attributes.at("period") : 3.0;
        const double absorbed = amount;
        if (absorbed <= 0) {
          continue;
        }
        petal_profile_value->sponge_damage.push_back(
            {absorbed, absorbed / std::max(0.001, period),
             change.kind == DamageKind::lightning});
        petal_profile_value->petal_counter += absorbed;
        amount = 0;
        record("damage-absorbed", slot.entity, target->life, petal_body->position, absorbed,
               "absorb", change.attacker, change.owner, change.attacker_life);
        break;
      }
      // Relic splits part of the hit across nearby flowers.
      if (change.cause != "relic-split") {
        bool has_relic = false;
        for (const auto& slot : petal_slots_) {
          if (slot.owner_life != target->life || slot.kind != Petal::relic ||
              !petal_enabled(slot)) {
            continue;
          }
          if (slot.entity.valid() && store_.find(slot.entity)) {
            has_relic = true;
          }
        }
        if (has_relic) {
          std::vector<const sim::Body*> nearby;
          for (const auto& [account, other] : players_.records()) {
            (void)account;
            if (other.phase != sim::PlayerPhase::alive || other.body == target->id) {
              continue;
            }
            const auto* other_body = store_.find(other.body);
            if (!other_body) {
              continue;
            }
            if ((other_body->position - target->position).length() > 2000) {
              continue;
            }
            nearby.push_back(other_body);
          }
          if (!nearby.empty()) {
            const double share = amount / static_cast<double>(nearby.size() + 1);
            amount = share;
            for (const auto* other : nearby) {
              DamageEvent split;
              split.target = other->id;
              split.attacker = change.attacker;
              split.owner = change.owner;
              split.attacker_life = change.attacker_life;
              split.amount = -share;
              split.kind = change.kind;
              split.cause = "relic-split";
              followups.push_back(split);
            }
            record("relic-split", target->id, target->life, target->position, share, "relic",
                   change.attacker, change.owner, change.attacker_life);
          }
        }
      }
      // Nazar absorbs almost all of a hit while it has charges.
      for (auto& slot : petal_slots_) {
        if (slot.owner_life != target->life || slot.kind != Petal::nazar ||
            !petal_enabled(slot)) {
          continue;
        }
        if (!slot.entity.valid() || !store_.find(slot.entity) || slot.charges <= 0) {
          continue;
        }
        if (amount <= 0) break;
        const double kept = amount * 0.02;
        record("damage-absorbed", slot.entity, target->life, target->position, amount - kept,
               "nazar-charge", change.attacker, change.owner, change.attacker_life);
        amount = kept;
        --slot.charges;
        if (slot.charges == 0) break_petal(slot.entity, "nazar-charges");
        break;
      }
    }
    if (value->kind == EntityKind::petal && value->petal == Petal::glass) {
      // Glass never loses health while it is out; it only expires on reload.
      record("damage-blocked", target->id, target->life, target->position, 0, "glass",
             change.attacker, change.owner, change.attacker_life);
      continue;
    }
    if (value->kind == EntityKind::petal && value->petal == Petal::chip &&
        change.kind == DamageKind::physical) {
      const double evasion = 0.9;
      if (rng_.unit(core::RngStream::effects) < evasion) {
        record("damage-dodged", target->id, target->life, target->position, 0, "chip",
               change.attacker, change.owner, change.attacker_life);
        continue;
      }
    }
    if (change.kind == DamageKind::physical) {
      const double armor = value->armor - value->status.armor_debuff;
      if (armor != 0 && amount > 0) {
        const double reduced = std::max(0.0, amount - armor * (1 - change.armor_pierce));
        record("damage-mitigated", target->id, target->life, target->position, amount - reduced,
               "armor", change.attacker, change.owner, change.attacker_life);
        amount = reduced;
      }
      if (value->kind == EntityKind::petal && value->petal == Petal::bone) {
        value->armor *= 0.5;
      }
      if (value->kind == EntityKind::player) {
        if (auto* root = active_root(target->life); root && root->charges > 0) {
          --root->charges;
          if (const auto* rules = definition_for_rarity(root->kind, root->rarity)) {
            if (const auto row = rules->attributes.find("flower_armor"); row != rules->attributes.end()) {
              value->armor = std::max(0.0, value->armor - row->second);
            }
          }
        }
      }
    } else if (change.kind == DamageKind::poison) {
      const auto& life_stats = stats_.find(target->life);
      const double resistance =
          life_stats == stats_.end() ? 0.0 : life_stats->second.poison_resistance;
      amount *= std::clamp(1.0 - resistance, 0.0, 1.0);
    }
    if (value->kind == EntityKind::player) {
      // The current Petals wiki explicitly orders Cotton/Lotus left to right:
      // an earlier Cotton can spend health before a later Lotus negates poison.
      std::vector<const PetalSlot*> absorbers;
      for (const auto& slot : petal_slots_) {
        if (slot.owner_life == target->life && petal_enabled(slot) &&
            (slot.kind == Petal::cotton ||
             (slot.kind == Petal::rubber && change.kind == DamageKind::lightning) ||
             (slot.kind == Petal::lotus && slot.copy_index == 0))) {
          absorbers.push_back(&slot);
        }
      }
      std::stable_sort(absorbers.begin(), absorbers.end(), [](const auto* left, const auto* right) {
        return left->loadout_slot < right->loadout_slot;
      });
      for (const auto* slot : absorbers) {
        if (slot->kind == Petal::lotus) {
          if (change.kind != DamageKind::poison || change.interval_seconds <= 0) continue;
          const auto* rules = definition_for_rarity(slot->kind, slot->rarity);
          if (!rules) continue;
          const auto attr = rules->attributes.find("poison_resistance");
          if (attr == rules->attributes.end()) continue;
          const double start = change.interval_start > 0 ? change.interval_start
                                                        : elapsed_ - change.interval_seconds;
          auto [budget, inserted] = lotus_budgets.try_emplace(
              std::tuple{target->id, slot->loadout_slot, start},
              attr->second * change.interval_seconds);
          (void)inserted;
          const double negated = std::min(amount, budget->second);
          amount -= negated;
          budget->second -= negated;
          continue;
        }
        auto* absorber = profile(slot->entity);
        if (!absorber || absorber->health <= 0 || amount <= 0) continue;
        const double absorbed = std::min(amount, absorber->health);
        absorber->health -= absorbed;
        amount -= absorbed;
        record("damage-absorbed", slot->entity, target->life, target->position, absorbed,
               slot->kind == Petal::rubber ? "rubber" : "cotton",
               change.attacker, change.owner, change.attacker_life);
      }
    }
    if (value->kind == EntityKind::mob && amount > 0 && change.owner.valid()) {
      const auto found = mob_brains_.find(target->id);
      if (found != mob_brains_.end() && found->second.behavior) {
        auto& brain = found->second;
        const bool firefly_radiation = (value->mob == Mob::firefly || value->mob == Mob::firefly_magic) &&
            (change.kind == DamageKind::radiation ||
             (change.kind == DamageKind::poison && change.cause == "radiation"));
        const bool gated = !firefly_radiation &&
            brain.behavior->aggro_min_rarity &&
            client_rarity(value->rarity) < client_rarity(*brain.behavior->aggro_min_rarity);
        // Passive mobs never retaliate from plain damage; only a forced
        // provocation (Uranium, Light Bulb) wakes them.
        // Petals and already-consumed projectiles provoke their living owner.
        // A live friendly mob instead provokes retaliation against its own body.
        // Require the damage's owner life so old sources cannot provoke after
        // their flower dies, respawns or leaves this world.
        const auto* owner = players_.find_account(change.owner);
        const auto* owner_body = owner ? store_.find(owner->body) : nullptr;
        const auto* owner_profile = owner ? profile(owner->body) : nullptr;
        const bool current_owner =
            owner && owner->phase == sim::PlayerPhase::alive &&
            owner->life == change.attacker_life && owner_body && owner_body->alive &&
            owner_body->life == owner->life && owner_profile &&
            owner_profile->kind == EntityKind::player && owner_profile->owner == change.owner &&
            owner_profile->health > 0;
        core::EntityId provoker = current_owner ? owner->body : core::EntityId{};
        if (current_owner) {
          const auto* attacker = store_.find(change.attacker);
          const auto* attacker_profile = profile(change.attacker);
          if (attacker && attacker->alive && attacker_profile &&
              attacker_profile->kind == EntityKind::mob &&
              attacker_profile->owner == change.owner &&
              attacker_profile->owner_life == change.attacker_life && attacker_profile->health > 0) {
            provoker = attacker->id;
          }
          // A colony reacts to damage to its own nest/queen, rather than
          // waking every ant of the same species elsewhere in the world.
          const Mob defender = value->mob == Mob::ant_hole ? Mob::ant_worker
                               : value->mob == Mob::ant_queen ? Mob::ant_soldier
                                                            : Mob::none;
          if (defender != Mob::none) {
            for (auto& [child_id, child_brain] : mob_brains_) {
              const auto* child = profile(child_id);
              if (!child || child->mob != defender || child->health <= 0 ||
                  child_brain.summoner != target->id) continue;
              child_brain.aggro = true;
              child_brain.provoked = true;
              child_brain.memory_until = elapsed_ + aggro_memory_seconds;
              child_brain.target = provoker;
            }
          }
        }
        if (!gated && current_owner && brain.behavior->aggro != MobAggro::object &&
            (brain.behavior->aggro != MobAggro::passive || value->mob == Mob::moth)) {
          brain.aggro = true;
          brain.provoked = true;
          if (value->mob == Mob::moth) brain.fled = true;
          brain.memory_until = elapsed_ + aggro_memory_seconds;
          brain.target = provoker;
        }
        brain.last_damage_time = elapsed_;
      }
    }
    if (value->status.shield > 0 && amount > 0) {
      const double absorbed = std::min(value->status.shield, amount);
      value->status.shield -= absorbed;
      value->status.shield = std::max(0.0, value->status.shield);
      record("shield-absorb", target->id, target->life, target->position, absorbed, "shield",
             change.attacker, change.owner, change.attacker_life);
      events_.back().damage_kind = change.kind;
      amount -= absorbed;
    }
    if (amount <= 0 && change.poison_dps <= 0 && change.armor_debuff == 0 &&
        change.heal_reduction == 0 && std::abs(change.slow_factor - 1) < 1e-9) {
      continue;
    }

    // Payload statuses apply even when the raw damage is fully mitigated.
    if (change.poison_dps > 0 && value->kind != EntityKind::petal) {
      PoisonEffect effect{change.poison_dps * source_talents.poison,
                          elapsed_ + change.poison_seconds * source_talents.poison_duration,
                          change.attacker, change.attacker_life, change.owner, change.poison_mob};
      auto& effects = value->status.poison_effects;
      const auto same = std::find_if(effects.begin(), effects.end(), [&](const auto& previous) {
        return previous.source == effect.source && previous.dps == effect.dps;
      });
      if (same == effects.end()) effects.push_back(effect);
      else same->until = std::max(same->until, effect.until);
      value->status.refresh_poison(elapsed_);
    }
    if (change.armor_debuff > 0) {
      value->status.armor_debuffs.push_back({change.armor_debuff,
          elapsed_ + change.armor_debuff_seconds, change.armor_debuff_stacks});
      value->status.refresh_armor_debuffs(elapsed_);
    }
    if (change.heal_reduction > 0) {
      // Frozen English tooltip: 20%, "Stacks with itself", duration 30s.
      // Per-hit expiry is a local model; the client exports no timer algorithm.
      value->status.healing_debuffs.emplace_back(change.heal_reduction,
                                                elapsed_ + change.heal_reduction_seconds);
      value->status.refresh_healing_debuffs(elapsed_);
    }
    if (change.slow_factor < 1 && change.slow_seconds > 0) {
      value->status.slow_factor = std::min(value->status.slow_factor, change.slow_factor);
      value->status.slow_until = std::max(value->status.slow_until, elapsed_ + change.slow_seconds);
      value->status.slow_rarity = change.slow_rarity;
      value->status.slow_electric = change.slow_electric;
    }
    if (change.knockback > 0 && value->map_object == MapObjectKind::none &&
        (value->kind == EntityKind::mob || value->kind == EntityKind::player)) {
      const auto direction = core::normalized_or(
          target->position - (change.attacker.valid() && profile(change.attacker)
                                  ? store_.find(change.attacker)->position
                                  : target->position),
          {1, 0}, 1e-9);
      value->knockback += direction * change.knockback;
    }

    if (amount <= 0) continue;
    const auto before = value->health;
    if (value->kind == EntityKind::player && amount >= before) {
      const auto talent = talent_stats(value->owner);
      if (talent.second_chance_seconds > 0 && second_chance_ready_[value->owner] <= elapsed_) {
        second_chance_ready_[value->owner] = elapsed_ + talent.second_chance_cooldown;
        value->status.invulnerable_until = elapsed_ + talent.second_chance_seconds;
        value->status.second_chance_until = value->status.invulnerable_until;
        amount = std::max(0.0, before - 1.0);
        record("second-chance", target->id, target->life, target->position,
               talent.second_chance_seconds, "fatal-damage", change.attacker, value->owner, target->life);
      }
    }
    value->health = std::clamp(before + (-amount), 0.0, value->max_health);
    const auto applied = value->health - before;
    if (applied == 0) {
      continue;
    }
    if (applied < 0 && value->kind == EntityKind::mob && value->mob == Mob::dandelion) {
      if (auto brain = mob_brains_.find(target->id);
          brain != mob_brains_.end() && !brain->second.dandelion_firing) {
        brain->second.dandelion_firing = true;
        brain->second.attack_timer = elapsed_;
      }
    }
    record("health-change", target->id, target->life, target->position, applied, change.cause,
           change.attacker, change.owner, change.attacker_life, amount);
    events_.back().damage_kind = change.kind;
    last_damage_[change.target] = change;
    if (value->health == 0) {
      if (value->kind == EntityKind::player) {
        value->killer_mob.reset();
        value->poison_death = change.kind == DamageKind::poison;
        if (const auto* attacker = profile(change.attacker);
            !value->poison_death && attacker && attacker->kind == EntityKind::mob &&
            attacker->mob != Mob::none) {
          value->killer_mob.emplace(attacker->mob, attacker->rarity);
        }
      }
    }
    if (value->kind == EntityKind::player && change.amount < 0) {
      std::vector<core::EntityId> powders;
      for (const auto& slot : petal_slots_) {
        if (slot.owner_life == target->life && petal_enabled(slot) &&
            slot.kind == Petal::powder && slot.entity.valid()) {
          powders.push_back(slot.entity);
        }
      }
      for (const auto powder : powders) break_petal(powder, "powder-flower-damaged");
    }
    if (value->kind == EntityKind::mob && change.owner.valid()) {
      contributions_[change.target][change.owner] += -applied;
      if (const auto ant = mob_brains_.find(change.target);
          ant != mob_brains_.end() && ant->second.summoner_kind == Mob::fire_ant_burrow &&
          profile(ant->second.summoner)) {
        // The burrow has no damageable body. Hits on its own swarm carry the
        // contribution and killer attribution through to its eventual reward.
        contributions_[ant->second.summoner][change.owner] += -applied;
        last_damage_[ant->second.summoner] = change;
      }
      const auto* attacking_petal = profile(change.attacker);
      const auto* flower = players_.find_life(change.attacker_life);
      if (attacking_petal && attacking_petal->petal == Petal::fang && flower &&
          flower->phase == sim::PlayerPhase::alive &&
          (change.cause == "petal-contact" || change.cause == "projectile-contact")) {
        double share = 0.35;
        if (const auto* rules = definition_for_rarity(Petal::fang, attacking_petal->rarity);
            rules != nullptr) {
          if (const auto found = rules->attributes.find("damage_healed");
              found != rules->attributes.end()) {
            share = found->second > 1 ? found->second / 100.0 : found->second;
          }
        }
        DamageEvent heal;
        heal.target = flower->body;
        heal.attacker = change.attacker;
        heal.owner = change.owner;
        heal.attacker_life = change.attacker_life;
        heal.amount = -applied * std::clamp(share, 0.0, 1.0) *
                      player_stats(flower->life).heal_multiplier;
        heal.cause = "fang-heal";
        apply_damage(heal);
      }
    }
    if (change.lifesteal > 0 && change.attacker.valid()) {
      const double healed = -applied * change.lifesteal;
      if (healed > 0) {
        DamageEvent followup;
        followup.target = change.attacker;
        followup.amount = healed;
        followup.kind = DamageKind::true_damage;
        followup.cause = "lifesteal";
        followups.push_back(followup);
      }
    }
    if (change.chain > 0 && change.chain_damage > 0) {
      spawn_lightning(change.attacker, change.owner, change.attacker_life, target->position,
                      change.chain_damage, change.chain, 260, 0.3);
    }
  }
  for (const auto& followup : followups) {
    auto* target = store_.find(followup.target);
    auto* value = profile(followup.target);
    if (!target || !value || !target->alive) {
      continue;
    }
    const double before = value->health;
    value->health = std::clamp(before + followup.amount, 0.0, value->max_health);
    if (value->health != before) {
      record("health-change", target->id, target->life, target->position, value->health - before,
             followup.cause, followup.attacker, followup.owner, followup.attacker_life,
             std::max(0.0, -followup.amount));
      events_.back().damage_kind = followup.kind;
    }
  }
  if (!pending_health_.empty()) {
    apply_health_changes();
  }
  for (auto& [id, segment] : profiles_) {
    (void)id;
    if (const auto* head = profile(segment.health_owner); head) {
      segment.health = head->health;
      segment.max_health = head->max_health;
      segment.status = head->status;
    }
  }
}

void WorldInstance::settle_deaths() {
  for (const auto& snapshot : store_.snapshot()) {
    auto* body = store_.find(snapshot.id);
    const auto* value = profile(snapshot.id);
    if (!body || !body->alive || !value || value->health > 0) {
      continue;
    }
    const auto kind = value->kind;
    const auto id = body->id;
    const auto life = body->life;
    const auto position = body->position;

    if (kind == EntityKind::player) {
      if (value->status.undead(elapsed_)) {
        continue;  // Bandage keeps a 0-health flower alive until it expires.
      }
      apply_petal_on_death(life);
      apply_death(life);
      continue;
    }
    if (kind == EntityKind::petal) {
      break_petal(id, "contact-damage");
      continue;
    }
    if (kind != EntityKind::mob) {
      erase_entity(id);
      continue;
    }
    if (value->map_object != MapObjectKind::none) {
      record("map-object-destroyed", id, life, position, 0,
             std::string(map_object_definition(value->map_object).sid));
      erase_entity(id);
      continue;  // Map-only targets never grant mob XP or catalogue drops.
    }
    if (value->health_owner.valid()) {
      erase_entity(id);
      continue;  // Leech body segments never award independent loot or XP.
    }
    if (value->mob == Mob::ant_egg && hatch_ant_egg(id)) {
      continue;
    }
    const auto found = mob_brains_.find(id);
    if (found != mob_brains_.end() && found->second.undead_until > elapsed_) {
      continue;
    }
    if (found != mob_brains_.end() && found->second.behavior) {
      const auto& mob_behavior = *found->second.behavior;
      if (value->mob == Mob::ant_hole) {
        mob_summon(id, const_cast<EntityProfile&>(*value), found->second);
      } else if (value->mob == Mob::dandelion) {
        release_dandelion_missiles(id, const_cast<EntityProfile&>(*value), found->second, true);
      }
      if (value->mob == Mob::bubble) {
        // The wiki establishes radial force, but not its radius or magnitude.
        // Keep those local values explicit; this burst does not queue invented damage.
        const double reach = mob_behavior.mechanic("deathKnockbackRadius", value->radius + 150);
        const double impulse = mob_behavior.mechanic("deathKnockbackSpeed", 600);
        for (auto& [other, target] : profiles_) {
          auto* target_body = store_.find(other);
          if (!target_body || !target_body->alive || other == id || target.health <= 0 ||
              (target.kind != EntityKind::player && target.kind != EntityKind::mob) ||
              target.mob == Mob::sponge || target.map_object != MapObjectKind::none ||
              (target.kind == EntityKind::mob &&
               behavior(target.mob).mechanic("immovable", 0) != 0)) continue;
          const auto offset = target_body->position - position;
          if (offset.length() > reach + target.radius) continue;
          target.knockback += core::normalized_or(offset, {1, 0}, 1e-9) * impulse;
        }
        record("mob-knockback-burst", id, life, position, reach, "bubble-death");
      }
      if (const auto* explode = mob_behavior.ability(MobAbilityKind::explode_on_death)) {
        const double radius = explode->radius > 0 ? explode->radius : 120;
        for (const auto& other : store_.snapshot()) {
          if (!other.alive || other.id == id) {
            continue;
          }
          auto* other_profile = profile(other.id);
          if (!other_profile || other_profile->kind != EntityKind::player) {
            continue;
          }
          const double distance = (other.position - position).length();
          if (distance > radius) {
            continue;
          }
          DamageEvent event;
          event.target = other.id;
          event.attacker = id;
          event.amount = -explode->damage;
          event.cause = "explode";
          apply_damage(event);
        }
        record("mob-explode", id, life, position, radius, "death");
      }
      for (const auto& ability : mob_behavior.abilities) {
        if (ability.kind == MobAbilityKind::summon && ability.trigger == MobTrigger::on_death) {
          mob_summon(id, const_cast<EntityProfile&>(*value), found->second);
        }
      }
    }

    const auto damage = last_damage_.find(id);
    const auto detail = damage == last_damage_.end() ? DamageEvent{} : damage->second;
    const auto* killer = detail.owner.valid() ? players_.find_account(detail.owner)
                                             : players_.find_life(detail.attacker_life);
    const auto* killer_body = killer ? store_.find(killer->body) : nullptr;
    const auto* killer_profile = killer ? profile(killer->body) : nullptr;
    const bool living_killer = killer && killer->phase == sim::PlayerPhase::alive &&
        killer_body && killer_body->alive && killer_profile && killer_profile->health > 0 &&
        (!detail.attacker_life.valid() || detail.attacker_life == killer->life);
    if (living_killer && value->mob != Mob::beetle_mummy &&
        value->owner != killer->account && !petals_disabled(killer->life)) {
      for (const auto& slot : petal_slots_) {
        if (slot.owner_life != killer->life || slot.kind != Petal::totem ||
            !petal_enabled(slot)) continue;
        auto* totem = profile(slot.entity);
        if (!totem || totem->health <= 0) continue;
        const auto* rules = definition_for_rarity(slot.kind, slot.rarity);
        const double duration = rules && rules->attributes.contains("duration")
            ? rules->attributes.at("duration") : 10;
        totem->healing_stack_expiry.push_back(elapsed_ + duration);
        totem->petal_counter = static_cast<double>(totem->healing_stack_expiry.size());
        const auto* totem_body = store_.find(slot.entity);
        record("totem-stack", slot.entity, killer->life,
               totem_body ? totem_body->position : killer_body->position,
               totem->petal_counter, "mob-last-hit", id, killer->account, killer->life);
      }
    }
    std::vector<core::EntityId> shared_segments;
    for (const auto& [other, other_profile] : profiles_) {
      if (other_profile.health_owner == id) shared_segments.push_back(other);
    }
    for (const auto segment : shared_segments) erase_entity(segment);
    for (auto& [other, other_brain] : mob_brains_) {
      if (other != id && other_brain.leader == id) {
        other_brain.leader = {};
        const auto* successor = profile(other);
        const auto* successor_behavior = other_brain.behavior;
        const bool retaliates = successor && successor_behavior &&
                                successor_behavior->aggro != MobAggro::passive &&
                                (!successor_behavior->aggro_min_rarity ||
                                 client_rarity(successor->rarity) >=
                                     client_rarity(*successor_behavior->aggro_min_rarity));
        // Garden-SuperHornet: Rare successors keep wandering at25; Epic+
        // successors turn toward the cutter and pursue at300.
        if (living_killer && retaliates) {
          other_brain.target = killer->body;
          other_brain.aggro = true;
          other_brain.provoked = true;
          other_brain.memory_until = elapsed_ + aggro_memory_seconds;
          other_brain.sampled_target = {};
          other_brain.movement_velocity = {};
        }
        record("mob-promoted", other, {}, position, 0, "segment-leader");
      }
    }
    record("death", id, life, position, 0, detail.cause, detail.attacker, detail.owner,
           detail.attacker_life);
    core::AccountId winner;
    double highest{};
    for (const auto& [account, contribution] : contributions_[id]) {
      record("reward-contribution", id, life, position, contribution, "mob-damage", {}, account);
      if (contribution > highest) {
        winner = account;
        highest = contribution;
      }
    }
    core::LifeId winner_life;
    if (const auto* player = players_.find_account(winner)) {
      winner_life = player->life;
    }
    const auto mob = value->mob;
    const auto rarity = value->rarity;
    const auto& definition = mob_definition(mob);
    if (winner.valid() && mob_defeat_handler_) {
      pending_mob_defeats_.push_back({
          winner,
          mob,
          rarity,
          drop_epoch_ + ":" + std::to_string(id_.value()) + ":defeat:" + std::to_string(id.slot) +
              ":" + std::to_string(id.generation),
          mob_experience(definition, rarity),
      });
    }
    erase_entity(id);
    // Personal loot: every contributor gets their own roll, owned by that
    // player's life, so a mob's reward can no longer be stolen by whoever
    // reaches the drop first.
    std::vector<std::pair<core::AccountId, core::LifeId>> recipients;
    recipients.reserve(contributions_[id].size() + 1);
    for (const auto& [contribution_account, contribution] : contributions_[id]) {
      if (!contribution_account.valid() || contribution <= 0) continue;
      core::LifeId contribution_life;
      if (const auto* contributor = players_.find_account(contribution_account)) {
        contribution_life = contributor->life;
      }
      if (!contribution_life.valid()) continue;
      recipients.emplace_back(contribution_account, contribution_life);
    }
    if (recipients.empty() && winner.valid() && winner_life.valid()) {
      recipients.emplace_back(winner, winner_life);
    }
    for (const auto& [recipient, recipient_life] : recipients) {
    std::size_t dropped = 0;
    for (const auto& loot : definition.drops) {
      const double extra = stats_.empty() ? 0.0 : 0.0;
      (void)extra;
      const auto reward_rarity = loot.roll(rarity, rng_.unit(core::RngStream::effects));
      if (!reward_rarity) {
        continue;
      }
      if (drops_.size() >= maximum_drops || store_.size() >= maximum_entities) {
        record("drop-capacity", id, life, position, 0, "mob-death");
        break;
      }
      const double angle = static_cast<double>(dropped++) * 2.4;
      const auto nearby = position + core::Vec2{std::cos(angle), std::sin(angle)} * 24;
      const auto drop_position = dropped == 1 || map_->blocked(nearby, 12) ? position : nearby;
      const auto drop = spawn_drop(loot.petal, *reward_rarity, drop_position, recipient_life);
      profiles_.at(drop).lifetime = elapsed_ + mob_drop_lifetime;
      record("drop-created", drop, recipient_life, drop_position, 1, "mob-death", id, recipient);
    }
    }
  }
}

}  // namespace florr::world
