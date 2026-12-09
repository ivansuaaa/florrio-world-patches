#include "world/world_instance.hpp"

#include "world/combat_math.hpp"
#include "world/rarity_radius.hpp"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>

namespace florr::world {
namespace {
std::uint64_t first_life(core::WorldInstanceId id) {
  if (!id.valid() || id.value() > 0xffff'ffffULL) {
    throw std::invalid_argument("World identity exceeds life namespace");
  }
  return ((id.value() - 1) << 32) + 1;
}

// Interpolate Garden's difficulty bands. Relative rarity weights and
// population timing are local settings, independent of the client display.
double rarity_center(double difficulty) {
  constexpr std::pair<double, double> centers[] = {{-5, -0.15}, {0, 0.2},  {10, 1.2}, {20, 2.2},
                                                   {30, 3.2},   {45, 4.2}, {65, 5.2}, {75, 5.7}};
  const auto upper = std::upper_bound(std::begin(centers), std::end(centers), difficulty,
                                      [](double value, auto point) { return value < point.first; });
  if (upper == std::begin(centers)) {
    return upper->second;
  }
  if (upper == std::end(centers)) {
    return centers[std::size(centers) - 1].second;
  }
  const auto lower = upper - 1;
  return std::lerp(lower->second, upper->second,
                   (difficulty - lower->first) / (upper->first - lower->first));
}

std::optional<Rarity> choose_spawn_rarity(const MobDefinition& mob, double difficulty,
                                          double sample, const MapSpawnArea& area) {
  if (area.force_rarity) {
    return mob.rarities[*area.force_rarity] ? area.force_rarity : std::nullopt;
  }
  const double center = rarity_center(difficulty);
  std::array<double, rarity_count> weights{};
  double total = 0;
  for (const auto& rarity : rarity_registry) {
    if (rarity.kind > Rarity::super || (area.max_rarity && rarity.kind > *area.max_rarity) ||
        !mob.rarities[rarity.kind]) {
      continue;
    }
    const double distance = rarity.client_id - center;
    const double weight = std::exp(-2.5 * distance * distance);
    weights[rarity.client_id] = weight;
    total += weight;
  }
  double roll = sample * total;
  for (const auto& rarity : rarity_registry) {
    const double weight = weights[rarity.client_id];
    if (roll < weight) {
      return rarity.kind;
    }
    roll -= weight;
  }
  return std::nullopt;
}
}  // namespace

WorldInstance::WorldInstance(core::WorldInstanceId id, GardenMap map, std::uint64_t seed,
                             std::shared_ptr<const WorldCatalog> catalog)
    : WorldInstance(id, std::make_shared<const GardenMap>(std::move(map)), seed,
                    std::move(catalog)) {}

WorldInstance::WorldInstance(core::WorldInstanceId id, std::shared_ptr<const GardenMap> map,
                             std::uint64_t seed, std::shared_ptr<const WorldCatalog> catalog)
    : id_(id), map_(std::move(map)), catalog_(std::move(catalog)), lives_(first_life(id)),
      store_(id), authority_(store_, 4096), players_(store_, authority_, id_, lives_), rng_(seed),
      drop_epoch_("replay-" + std::to_string(id.value()) + "-" + std::to_string(seed)),
      entity_index_(map_ ? map_->bounds() : core::Aabb{}, 16, 8) {
  if (!id_.valid() || !map_) {
    throw std::invalid_argument("WorldInstance requires a valid identity");
  }
  spawn_slots_.reserve(map_->spawn_areas().size());
  // Recording windows contain about 1.3 heads / million square units at
  // TMJ density 1.4. These rounded local fits retain regional density ratios;
  // body segments do not consume independent natural-spawn slots.
  const double area_per_mob = map_->map_id() == "garden" ? 1'100'000.0
                             : map_->map_id() == "jungle" ? 1'050'000.0
                                                          : 1'000'000.0;
  for (const auto& area : map_->spawn_areas()) {
    const double capacity =
        std::min(std::max(1.0, std::ceil(area.area / area_per_mob * area.density)),
                 static_cast<double>(maximum_ecology_mobs));
    spawn_slots_.push_back({&area, area.extra_spawn_delay, static_cast<std::size_t>(capacity)});
  }
  authority_.set_movement_filter([this](core::EntityId body, core::Vec2 from, core::Vec2 target) {
    const auto* profile_value = profile(body);
    const double radius = profile_value ? profile_value->radius : player_radius;
    return map_->resolve_move(from, target - from, radius);
  });
}

void WorldInstance::set_catalog(std::shared_ptr<const WorldCatalog> catalog) {
  if (!catalog) {
    throw std::invalid_argument("World catalog must not be null");
  }
  catalog_ = std::move(catalog);
}
const PetalDefinition& WorldInstance::petal_definition(Petal kind) const {
  if (!catalog_) {
    throw std::logic_error("WorldInstance has no content catalog");
  }
  return catalog_->petal(kind);
}
const MobDefinition& WorldInstance::mob_definition(Mob kind) const {
  if (!catalog_) {
    throw std::logic_error("WorldInstance has no content catalog");
  }
  return catalog_->mob(kind);
}
const PetalRarityRules* WorldInstance::definition_for_rarity(Petal kind, Rarity rarity) const {
  const auto& definition = petal_definition(kind);
  const auto& row = definition.rarities[rarity];
  return row ? &*row : nullptr;
}

void WorldInstance::set_combat_rules(const CombatRules& rules) {
  const double values[]{rules.orbit_speed,         rules.neutral_radius,     rules.attack_radius,
                        rules.defend_radius,       rules.pickup_radius,      rules.mob_speed,
                        rules.mob_aggro_radius,    rules.projectile_speed,   rules.projectile_lifetime,
                        rules.missile_activation,  rules.rose_activation,    rules.rose_heal,
                        rules.respawn_protection};
  for (const auto value : values) {
    if (!std::isfinite(value) || !(value > 0) || value > 10000) {
      throw std::invalid_argument("Invalid local combat rule");
    }
  }
  combat_rules_ = rules;
}
void WorldInstance::set_drop_epoch(std::string epoch) {
  if (epoch.empty() || epoch.size() > 160 || drop_sequence_ != 0) {
    throw std::invalid_argument("Drop epoch must be fixed before the first drop");
  }
  drop_epoch_ = std::move(epoch);
}
void WorldInstance::enqueue_join(core::AccountId account, core::ConnectionId connection) {
  if (!account.valid() || !connection.valid() || join_queue_.size() >= 1024) {
    throw std::invalid_argument("Invalid or saturated world join");
  }
  join_queue_.push_back({account, connection});
}
void WorldInstance::enqueue_leave(core::ConnectionId connection, sim::LeaveKind kind) {
  if (connection.valid() && leave_queue_.size() < 1024) {
    leave_queue_.push_back({connection, kind});
  }
}
bool WorldInstance::enqueue_input(core::ConnectionId connection, core::LifeId life,
                                  const sim::PlayerInput& input) {
  if (!connection.valid() || !life.valid() || !input.finite() ||
      (!input_queue_.contains(connection) && input_queue_.size() >= 1024)) {
    return false;
  }
  auto& slot = input_queue_[connection];
  if (slot.life.valid() && slot.input.sequence > input.sequence) {
    return false;
  }
  slot = {connection, life, input};
  return true;
}
void WorldInstance::enqueue_kill(core::LifeId life) {
  if (life.valid() && kill_queue_.size() < 1024) {
    kill_queue_.push_back(life);
  }
}
void WorldInstance::enqueue_fixture(std::string name) {
  if (name != "default" && name != "empty" && name != "arena" && name != "target" &&
      name != "orbit" && name != "death" && name != "drop" && name != "wall" &&
      name != "flower-mobs" && name != "recorded-native" && name != "recorded-dandelion" &&
      name != "recorded-ocean-jungle" && name != "recorded-sewers-battery" &&
      name != "recorded-dandelion-death" && name != "recorded-poison-contact" &&
      name != "recorded-worm" && name != "disabled-petals") {
    throw std::invalid_argument("Unknown world fixture");
  }
  fixture_requested_ = std::move(name);
}
void WorldInstance::enqueue_expire(core::AccountId account) {
  if (account.valid() && expire_queue_.size() < 1024) {
    expire_queue_.push_back(account);
  }
}
void WorldInstance::expire_account(core::AccountId account) {
  // Home-map selection can be followed by Ready in the same request batch.
  // Release source authority now, including a not-yet-applied join.
  const auto clear_connection = [this](core::ConnectionId connection) {
    input_queue_.erase(connection);
    respawn_queue_.erase(connection);
    std::erase_if(leave_queue_, [connection](const auto& entry) {
      return entry.connection == connection;
    });
  };
  std::erase_if(join_queue_, [account, &clear_connection](const auto& entry) {
    if (entry.account != account) return false;
    clear_connection(entry.connection);
    return true;
  });
  std::erase(expire_queue_, account);
  pending_loadouts_.erase(account);
  pending_names_.erase(account);
  pending_talents_.erase(account);
  pending_levels_.erase(account);
  loadouts_.erase(account);
  names_.erase(account);
  talents_.erase(account);
  levels_.erase(account);
  second_chance_ready_.erase(account);
  if (const auto* player = players_.find_account(account)) {
    const auto life = player->life;
    const auto connection = player->controller;
    clear_connection(connection);
    if (life.valid()) {
      std::erase_if(rescue_queue_, [life](const auto& request) {
        return request.rescuer_life == life || request.target_life == life;
      });
    }
    (void)players_.expire(account);
    if (life.valid()) remove_owned_entities(life);
  }
  remove_orphans();
  interest_index_state_ = InterestIndex::unavailable;
}
void WorldInstance::enqueue_respawn(core::ConnectionId connection, core::LifeId life) {
  if (connection.valid() && life.valid() &&
      (respawn_queue_.contains(connection) || respawn_queue_.size() < 1024)) {
    respawn_queue_[connection] = life;
  }
}

void WorldInstance::enqueue_rescue(core::ConnectionId rescuer, core::LifeId rescuer_life,
                                   core::LifeId target_life) {
  if (rescuer.valid() && rescuer_life.valid() && target_life.valid() &&
      rescue_queue_.size() < 1024) {
    rescue_queue_.push_back({rescuer, rescuer_life, target_life});
  }
}

std::optional<core::Vec2> WorldInstance::safe_near(core::Vec2 center, double radius,
                                                   const MapShape* region,
                                                   core::EntityId ignore) const {
  if (!center.finite() || !(radius >= 0)) {
    return {};
  }
  for (unsigned sample = 0; sample < 129; ++sample) {
    const double angle = static_cast<double>(sample % 16) * tau / 16;
    const double distance = sample == 0 ? 0 : radius * std::ceil(sample / 16.0) / 8;
    const auto point = center + core::Vec2{std::cos(angle), std::sin(angle)} * distance;
    if ((region && !region->contains(point, 0)) || map_->blocked(point, player_radius)) {
      continue;
    }
    if (position_available(point, player_radius, ignore)) {
      return point;
    }
  }
  return {};
}

const CheckpointProgress* WorldInstance::checkpoint_progress(core::AccountId account) const {
  const auto found = checkpoints_.find(account);
  return found == checkpoints_.end() ? nullptr : &found->second;
}

void WorldInstance::restore_checkpoint(core::AccountId account,
                                       const CheckpointProgress& progress) {
  if (!account.valid() || progress.map_id.empty() || progress.map_id.size() > 128 ||
      progress.checkpoint_id.empty() || progress.checkpoint_id.size() > 256 || progress.tier < 0) {
    throw std::invalid_argument("Invalid checkpoint progress");
  }
  checkpoints_[account] = progress;
}

void WorldInstance::update_checkpoints() {
  for (const auto& [account, player] : players_.records()) {
    const auto* body = store_.find(player.body);
    if (player.phase != sim::PlayerPhase::alive || !body || !body->alive) {
      continue;
    }
    for (const auto& checkpoint : map_->checkpoints()) {
      if (!checkpoint.contains(body->position)) {
        continue;
      }
      const auto* previous = checkpoint_progress(account);
      if (previous && previous->map_id == map_->map_id() &&
          (previous->checkpoint_id == checkpoint.id || previous->tier > checkpoint.level)) {
        continue;
      }
      CheckpointProgress next{map_->map_id(),
                              checkpoint.id,
                              checkpoint.level,
                              tick_,
                              previous ? previous->death_count : 0,
                              true};
      bool committed = true;
      try {
        if (checkpoint_handler_) {
          committed = checkpoint_handler_(account, next);
        }
      } catch (const std::exception&) {
        committed = false;
      }
      if (!committed) {
        record("checkpoint-pending", player.body, player.life, body->position, checkpoint.level,
               checkpoint.id);
        continue;
      }
      checkpoints_[account] = next;
      record("checkpoint", player.body, player.life, body->position, checkpoint.level,
             checkpoint.id);
    }
  }
}

std::optional<TransferPlayer> WorldInstance::transfer_snapshot(core::AccountId account) const {
  const auto* player = players_.find_account(account);
  const auto* body = player ? store_.find(player->body) : nullptr;
  const auto* value = body ? profile(body->id) : nullptr;
  if (!player || player->phase != sim::PlayerPhase::alive || !player->controller.valid() || !body ||
      !body->alive || !value || !(value->health > 0)) {
    return {};
  }
  TransferPlayer result{account,       player->controller, player->life, body->position,
                        value->health, value->max_health,  value->name};
  if (const auto* equipped = loadout(account)) {
    result.loadout = *equipped;
  } else if (catalog_) {
    const auto& starter = catalog_->starting_petals();
    for (std::size_t i = 0; i < starter.size() && i < talent_stats(player->account).slots; ++i) {
      result.loadout[i].kind = starter[i];
    }
  }
  if (const auto found = talents_.find(account); found != talents_.end()) result.talents = found->second;
  result.level = player_level(account);
  if (const auto ready = second_chance_ready_.find(account); ready != second_chance_ready_.end())
    result.second_chance_remaining = std::max(0.0, ready->second - elapsed_);
  if (const auto* progress = checkpoint_progress(account)) {
    result.checkpoint = *progress;
  }
  return result;
}

bool WorldInstance::can_receive_transfer(core::AccountId account, core::Vec2 position) const {
  if (!account.valid() || !position_available(position, player_radius) ||
      store_.size() + active_loadout_slots + 1 >= maximum_entities) {
    return false;
  }
  if (const auto* player = players_.find_account(account);
      player && player->phase != sim::PlayerPhase::departed) {
    return false;
  }
  return true;
}

std::optional<core::Vec2> WorldInstance::available_transfer_point(core::AccountId account,
                                                                  core::Vec2 position) const {
  const auto point = free_near(position, player_radius);
  return point && can_receive_transfer(account, *point) ? point : std::nullopt;
}

bool WorldInstance::detach_transfer(core::AccountId account, core::LifeId expected_life) {
  const auto* player = players_.find_account(account);
  if (!player || player->life != expected_life || player->phase != sim::PlayerPhase::alive ||
      !player->controller.valid()) {
    return false;
  }
  const auto connection = player->controller;
  input_queue_.erase(connection);
  respawn_queue_.erase(connection);
  std::erase_if(rescue_queue_, [&](const auto& request) {
    return request.rescuer_life == expected_life || request.target_life == expected_life;
  });
  const auto result = players_.leave(connection, sim::LeaveKind::transfer);
  if (!result.ok) {
    return false;
  }
  remove_owned_entities(expected_life);
  remove_orphans();
  record("transfer-detached", {}, expected_life, map_->spawn_point());
  interest_index_state_ = InterestIndex::unavailable;
  return true;
}

bool WorldInstance::accept_transfer(const TransferPlayer& incoming, core::Vec2 position) {
  if (!incoming.connection.valid() || !incoming.life.valid() || !(incoming.health > 0) ||
      !std::isfinite(incoming.health) || !std::isfinite(incoming.max_health) ||
      !can_receive_transfer(incoming.account, position)) {
    return false;
  }
  if (const auto* controlled = players_.find_connection(incoming.connection);
      controlled && controlled->account != incoming.account) {
    return false;
  }
  talents_[incoming.account] = incoming.talents;
  levels_[incoming.account] = incoming.level;
  second_chance_ready_[incoming.account] = elapsed_ + incoming.second_chance_remaining;
  pending_talents_.erase(incoming.account);
  pending_levels_.erase(incoming.account);
  names_[incoming.account] = incoming.name;
  pending_names_.erase(incoming.account);
  loadouts_[incoming.account] = incoming.loadout;
  pending_loadouts_.erase(incoming.account);
  if (incoming.checkpoint) {
    restore_checkpoint(incoming.account, *incoming.checkpoint);
  }
  const auto result = players_.join(incoming.account, incoming.connection, position);
  if (!result.ok) {
    return false;
  }
  EntityProfile value;
  value.kind = EntityKind::player;
  value.name = incoming.name;
  value.radius = player_radius;
  value.health = incoming.health;
  value.max_health = std::max(incoming.health, incoming.max_health);
  value.damage = level_base_stats(incoming.level).body_damage * talent_stats(incoming.account).body_damage;
  value.owner = incoming.account;
  value.owner_life = result.life;
  value.status.invulnerable_until = elapsed_ + combat_rules_.respawn_protection;
  profiles_[result.body] = std::move(value);
  equip_initial_petals(result.life);
  input_queue_.erase(incoming.connection);
  record("transfer-accepted", result.body, result.life, position, 0, map_->map_id());
  interest_index_state_ = InterestIndex::unavailable;
  return true;
}

std::optional<core::Vec2> WorldInstance::available_spawn(core::AccountId account) const {
  if (const auto* progress = checkpoint_progress(account);
      progress && progress->eligible && progress->map_id == map_->map_id()) {
    for (const auto& checkpoint : map_->checkpoints()) {
      if (checkpoint.id == progress->checkpoint_id && checkpoint.level == progress->tier) {
        if (const auto point = safe_near(checkpoint.center, 256, &checkpoint.shape)) {
          return point;
        }
      }
    }
  }
  const auto available = [&](core::Vec2 point) { return position_available(point, player_radius); };
  for (unsigned attempt = 0; attempt < 128; ++attempt) {
    const auto point = map_->spawn_point() + core::Vec2{static_cast<double>(attempt % 16) * 64,
                                                        static_cast<double>(attempt / 16) * 64};
    if (available(point)) {
      return point;
    }
  }
  for (const auto& area : map_->respawn_areas()) {
    const core::Aabb interior{area.bounds.min_x + player_radius, area.bounds.min_y + player_radius,
                              area.bounds.max_x - player_radius, area.bounds.max_y - player_radius};
    if (!interior.valid()) {
      continue;
    }
    if (interior.contains(core::aabb_around(area.center, 0)) && available(area.center)) {
      return area.center;
    }
    for (unsigned sample = 0; sample < 25; ++sample) {
      const core::Vec2 point{std::lerp(interior.min_x, interior.max_x, (sample % 5) / 4.0),
                             std::lerp(interior.min_y, interior.max_y, (sample / 5) / 4.0)};
      if (available(point)) {
        return point;
      }
    }
  }
  return std::nullopt;
}
void WorldInstance::apply_join(const JoinQueueEntry& entry) {
  const auto* previous = players_.find_account(entry.account);
  const auto previous_life = previous ? previous->life : core::LifeId{};
  const bool new_life = !previous || previous->phase == sim::PlayerPhase::departed;
  const auto spawn = new_life ? available_spawn(entry.account) : std::optional{map_->spawn_point()};
  if (!spawn) {
    record("join-rejected", {}, {}, map_->spawn_point(), 0, "no-safe-spawn");
    return;
  }
  const auto result = players_.join(entry.account, entry.connection, *spawn);
  if (!result.ok) {
    record("join-rejected", {}, {}, map_->spawn_point());
    return;
  }
  if (!profiles_.contains(result.body)) {
    EntityProfile profile_value;
    profile_value.kind = EntityKind::player;
    if (const auto found = names_.find(entry.account);
        found != names_.end() && !found->second.empty()) {
      profile_value.name = found->second;
    } else {
      profile_value.name = "Local guest";
    }
    profile_value.radius = player_radius;
    const auto base = level_base_stats(player_level(entry.account));
    const auto talent = talent_stats(entry.account);
    profile_value.health = level_health(player_level(entry.account), talent.health);
    profile_value.max_health = profile_value.health;
    profile_value.damage = base.body_damage * talent.body_damage;
    profile_value.owner = entry.account;
    profile_value.owner_life = result.life;
    profiles_[result.body] = std::move(profile_value);
    equip_initial_petals(result.life);
    recompute_player_stats(result.life);
    profiles_.at(result.body).health = profiles_.at(result.body).max_health;
  }
  const auto* body = store_.find(result.body);
  record(previous_life == result.life ? "reattach" : "join", result.body, result.life,
         body ? body->position : map_->spawn_point());
}
void WorldInstance::remove_owned_entities(core::LifeId life) {
  std::vector<core::EntityId> removed;
  for (const auto& [entity, value] : profiles_) {
    if (value.owner_life == life && value.kind != EntityKind::player &&
        value.kind != EntityKind::drop) {
      removed.push_back(entity);
    }
  }
  for (const auto entity : removed) {
    erase_entity(entity);
  }
  std::erase_if(petal_slots_, [life](const PetalSlot& slot) { return slot.owner_life == life; });
  const auto* player = players_.find_life(life);
  if (!player || player->phase != sim::PlayerPhase::dead) stats_.erase(life);
}
void WorldInstance::remove_orphans() {
  std::vector<core::LifeId> removed_lives;
  for (const auto& slot : petal_slots_) {
    const auto* player = players_.find_life(slot.owner_life);
    if (!player || player->phase != sim::PlayerPhase::alive) {
      removed_lives.push_back(slot.owner_life);
    }
  }
  for (const auto life : removed_lives) {
    remove_owned_entities(life);
  }
  std::erase_if(profiles_, [this](const auto& entry) { return !store_.find(entry.first); });
}
void WorldInstance::apply_leave(const LeaveQueueEntry& entry) {
  const auto* previous = players_.find_connection(entry.connection);
  const auto life = previous ? previous->life : core::LifeId{};
  const auto result = players_.leave(entry.connection, entry.kind);
  if (!result.ok) {
    return;
  }
  if (result.bodyRemoved) {
    remove_owned_entities(life);
    remove_orphans();
  }
  record("leave", {}, life, map_->spawn_point(),
         static_cast<double>(static_cast<std::uint8_t>(entry.kind)));
}
void WorldInstance::apply_death(core::LifeId life) {
  const auto retained_appearance = flower_appearance(life);
  // Sacrifice: consumed on death to summon a mob from the local spawn pool.
  for (auto& slot : petal_slots_) {
    if (slot.owner_life != life || slot.kind != Petal::sacrifice) {
      continue;
    }
    if (!slot.entity.valid() || !store_.find(slot.entity)) {
      continue;
    }
    const auto* dying = players_.find_life(life);
    const auto* dying_body = dying ? store_.find(dying->body) : nullptr;
    if (dying_body == nullptr) {
      break;
    }
    const MapSpawnArea* chosen_area{};
    const MapSpawnArea* fallback_area{};
    for (const auto& spawn : spawn_slots_) {
      if (spawn.area == nullptr) {
        continue;
      }
      if (fallback_area == nullptr) {
        fallback_area = spawn.area;
      }
      if (spawn.area->contains(dying_body->position)) {
        chosen_area = spawn.area;
        break;
      }
    }
    if (chosen_area == nullptr) {
      chosen_area = fallback_area;
    }
    if (chosen_area != nullptr && !chosen_area->mobs.empty()) {
      double total = 0;
      for (const auto& entry : chosen_area->mobs) {
        total += entry.weight;
      }
      if (total > 0) {
        double roll = rng_.unit(core::RngStream::effects) * total;
        Mob picked = chosen_area->mobs.front().kind;
        for (const auto& entry : chosen_area->mobs) {
          roll -= entry.weight;
          if (roll <= 0) {
            picked = entry.kind;
            break;
          }
        }
        const auto& definition = mob_definition(picked);
        Rarity rarity = slot.rarity;
        if (!definition.rarities[rarity]) {
          rarity = Rarity::common;
        }
        if (definition.rarities[rarity]) {
          const auto summoned =
              spawn_mob_near(picked, rarity, dying_body->position + core::Vec2{40, 0});
          if (summoned.valid()) {
            record("sacrifice", summoned, life, dying_body->position, 0,
                   std::string(mob_sid(picked)));
          }
        }
      }
    }
    break_petal(slot.entity, "sacrifice");
    break;
  }
  const auto result = players_.kill(life);
  if (!result.ok) {
    return;
  }
  const auto* player = players_.find_life(life);
  if (player) {
    if (auto found = checkpoints_.find(player->account); found != checkpoints_.end()) {
      auto next = found->second;
      ++next.death_count;
      bool committed = true;
      try {
        if (checkpoint_handler_) {
          committed = checkpoint_handler_(player->account, next);
        }
      } catch (const std::exception&) {
        committed = false;
      }
      if (committed) {
        found->second = next;
      }
    }
  }
  if (player && player->controller.valid()) {
    input_queue_.erase(player->controller);
  }
  if (auto* value = profile(result.body)) {
    value->death_appearance_flags = retained_appearance;
    if (value->health > 0) {
      value->killer_mob.reset();
      value->poison_death = false;
    }
    value->health = 0;
  }
  const auto damage = last_damage_.find(result.body);
  const auto detail = damage == last_damage_.end() ? DamageEvent{} : damage->second;
  const auto* body = store_.find(result.body);
  record("death", result.body, life, body ? body->position : map_->spawn_point(), 0,
         detail.cause.empty() ? "development-kill" : detail.cause, detail.attacker, detail.owner,
         detail.attacker_life);
  remove_owned_entities(life);
}
void WorldInstance::apply_respawn(const RespawnQueueEntry& entry) {
  const auto* previous = players_.find_connection(entry.connection);
  if (!previous || previous->life != entry.life || previous->phase != sim::PlayerPhase::dead) {
    record("respawn-rejected", {}, entry.life, map_->spawn_point());
    return;
  }
  const auto spawn = available_spawn(previous->account);
  if (!spawn) {
    record("respawn-rejected", {}, entry.life, map_->spawn_point(), 0, "no-safe-spawn");
    return;
  }
  const auto previous_body = previous->body;
  const auto account = previous->account;
  const auto result = players_.respawn(entry.connection, entry.life, *spawn);
  if (!result.ok) {
    record("respawn-rejected", {}, entry.life, map_->spawn_point());
    return;
  }
  remove_owned_entities(entry.life);
  profiles_.erase(previous_body);
  EntityProfile profile_value;
  profile_value.kind = EntityKind::player;
  if (const auto found = names_.find(account); found != names_.end() && !found->second.empty()) {
    profile_value.name = found->second;
  } else {
    profile_value.name = "Local guest";
  }
  profile_value.radius = player_radius;
  const auto base = level_base_stats(player_level(account));
  const auto talent = talent_stats(account);
  profile_value.health = level_health(player_level(account), talent.health);
  profile_value.max_health = profile_value.health;
  profile_value.damage = base.body_damage * talent.body_damage;
  profile_value.status.invulnerable_until = elapsed_ + combat_rules_.respawn_protection;
  if (const auto* player = players_.find_life(result.life)) {
    profile_value.owner = player->account;
    profile_value.owner_life = result.life;
  }
  profiles_[result.body] = std::move(profile_value);
  equip_initial_petals(result.life);
  unrevivable_until_.erase(account);
  input_queue_.erase(entry.connection);
  if (const auto* body = store_.find(result.body)) {
    record("respawn", result.body, result.life, body->position);
  }
}
bool WorldInstance::rescue_player(core::LifeId rescuer_life, core::LifeId target_life,
                                  double protection, double cooldown) {
  if (map_->map_id() == "hel" || rescuer_life == target_life) {
    return false;
  }
  const auto* rescuer = players_.find_life(rescuer_life);
  const auto* target = players_.find_life(target_life);
  const auto* source_body = rescuer ? store_.find(rescuer->body) : nullptr;
  const auto* target_body = target ? store_.find(target->body) : nullptr;
  const auto* target_profile = target_body ? profile(target_body->id) : nullptr;
  if (!rescuer || rescuer->phase != sim::PlayerPhase::alive || !source_body ||
      !source_body->alive || !target || target->phase != sim::PlayerPhase::dead ||
      !target->controller.valid() || !target_body || !target_profile ||
      (source_body->position - target_body->position).length() > 250 ||
      unrevivable_until_[target->account] > elapsed_) {
    return false;
  }
  const auto spawn = safe_near(target_body->position, 128, nullptr, target->body);
  if (!spawn) {
    return false;
  }
  const auto old_body = target->body;
  const auto target_account = target->account;
  const auto target_connection = target->controller;
  auto next_profile = *target_profile;
  const auto revived = players_.respawn(target_connection, target_life, *spawn);
  if (!revived.ok) {
    return false;
  }
  remove_owned_entities(target_life);
  profiles_.erase(old_body);
  next_profile.owner_life = revived.life;
  next_profile.health = next_profile.max_health;
  next_profile.status = {};
  next_profile.status.invulnerable_until = elapsed_ + protection;
  next_profile.killer_mob.reset();
  next_profile.poison_death = false;
  next_profile.knockback = {};
  profiles_[revived.body] = std::move(next_profile);
  equip_initial_petals(revived.life);
  unrevivable_until_[target_account] = elapsed_ + cooldown;
  input_queue_.erase(target_connection);
  respawn_queue_.erase(target_connection);
  record("rescue", revived.body, revived.life, *spawn, protection, "yggdrasil", rescuer->body,
         rescuer->account, rescuer_life);
  return true;
}
bool WorldInstance::apply_input(const InputQueueEntry& entry, double dt, bool continuing) {
  const auto* current = players_.find_life(entry.life);
  const auto* current_profile = current ? profile(current->body) : nullptr;
  double speed_scale = player_stats(entry.life).speed_multiplier;
  if (current_profile) {
    speed_scale *= current_profile->status.movement_scale(elapsed_);
    // The wiki establishes slower underground movement but not its exact rate.
    if (current_profile->status.burrow_until > elapsed_) speed_scale *= 0.5;
  }
  const double speed = 312.5 * std::max(0.01, speed_scale);
  const auto status = continuing
      ? players_.continue_input(entry.connection, entry.life, dt, speed, 100.0, 1e-3)
      : players_.apply_input(entry.connection, entry.life, entry.input, dt, speed, 100.0, 1e-3);
  if (status == sim::InputApplyStatus::rejected) {
    record("input-rejected", {}, entry.life, map_->spawn_point(),
           static_cast<double>(entry.input.sequence));
    return false;
  }
  const auto* player = players_.find_connection(entry.connection);
  const auto* body = player ? store_.find(player->body) : nullptr;
  if (body) {
    record(status == sim::InputApplyStatus::applied ? "move" : "stop", body->id, entry.life,
           body->position, entry.input.distance);
  }
  return true;
}

const Loadout* WorldInstance::loadout(core::AccountId account) const {
  const auto found = loadouts_.find(account);
  return found == loadouts_.end() ? nullptr : &found->second;
}
void WorldInstance::enqueue_name(core::AccountId account, std::string name) {
  if (!account.valid()) {
    throw std::invalid_argument("Invalid name account");
  }
  pending_names_[account] = std::move(name);
}
void WorldInstance::enqueue_loadout(core::AccountId account, const Loadout& loadout_value) {
  if (!account.valid()) {
    throw std::invalid_argument("Invalid loadout account");
  }
  for (const auto& item : loadout_value) {
    if (item.kind != Petal::none &&
        (!catalog_ || !catalog_->petal(item.kind).rarities[item.rarity])) {
      throw std::invalid_argument("Loadout item is absent from the catalog");
    }
  }
  pending_loadouts_[account] = loadout_value;
}
TalentEffects WorldInstance::talent_stats(core::AccountId account) const {
  const auto found = talents_.find(account);
  return found == talents_.end() ? TalentEffects{} : talent_effects(found->second);
}
const TalentSet& WorldInstance::player_talents(core::AccountId account) const {
  static const TalentSet empty;
  const auto found = talents_.find(account);
  return found == talents_.end() ? empty : found->second;
}
std::uint32_t WorldInstance::player_level(core::AccountId account) const {
  const auto found = levels_.find(account);
  return found == levels_.end() ? 1 : found->second;
}
void WorldInstance::enqueue_talents(core::AccountId account, const TalentSet& talents) {
  if (!account.valid()) throw std::invalid_argument("Invalid talent account");
  for (const auto id : talents) if (!talent_definition(id)) throw std::invalid_argument("Unknown talent");
  pending_talents_[account] = talents;
}
void WorldInstance::enqueue_level(core::AccountId account, std::uint32_t level) {
  if (!account.valid() || level < 1 || level > 200) throw std::invalid_argument("Invalid player level");
  pending_levels_[account] = level;
}
unsigned WorldInstance::petal_copies(core::LifeId life, Petal kind, Rarity rarity,
                                      std::size_t index) const {
  const auto& definition = petal_definition(kind);
  const auto& rules = definition.rarities[rarity];
  const unsigned original = rules ? static_cast<unsigned>(std::max(1.0, rules->num_copies.value_or(1))) : 1;
  const auto* player = players_.find_life(life);
  const auto talent = player ? talent_stats(player->account) : TalentEffects{};
  unsigned copies = original;
  if (definition.stackable && kind != Petal::coral && petal_sid(kind) != "fragment") {
    if (original >= 2) copies += std::min(2u, talent.duplicator);
    if (index == 0 && talent.duplicator >= 3 &&
        (client_rarity(rarity) < 8 || talent.duplicator >= 4)) ++copies;
  }
  return std::min(copies, 32u);
}
void WorldInstance::equip_slot(core::LifeId life, std::size_t index, const LoadoutPetal& item,
                                 core::Vec2 position, bool swapped) {
  const auto* player = players_.find_life(life);
  const auto talent = player ? talent_stats(player->account) : TalentEffects{};
  const auto& behavior = petal_behavior(item.kind);
  const bool burst = behavior.ability == PetalAbility::multi_projectile;
  const unsigned copies = burst ? 1 : petal_copies(life, item.kind, item.rarity, index);
  for (unsigned copy = 0; copy < copies; ++copy) {
    spawn_petal_from_catalog(life, item.kind, item.rarity, position, combat_rules_.neutral_radius, 0);
    auto& slot = petal_slots_.back();
    slot.loadout_slot = index;
    slot.copy_index = copy;
    slot.copies = copies;
    if (swapped && !petal_definition(item.kind).passive) {
      erase_entity(slot.entity);
      slot.entity = {};
      slot.reload_duration = std::max(talent.swap_reload_seconds, slot.reload_seconds * talent.reload);
      slot.reload_remaining = slot.reload_duration;
      slot.swapped_reload = true;
    }
  }
}
void WorldInstance::equip_initial_petals(core::LifeId life) {
  const auto* player = players_.find_life(life);
  const auto* body = player ? store_.find(player->body) : nullptr;
  if (!body || !catalog_) {
    return;
  }
  Loadout initial{};
  if (const auto* saved = loadout(player->account)) {
    initial = *saved;
  } else {
    const auto& starter = catalog_->starting_petals();
    for (std::size_t i = 0; i < starter.size() && i < talent_stats(player->account).slots; ++i) {
      initial[i].kind = starter[i];
    }
  }
  const auto position = body->position;
  for (std::size_t index = 0; index < talent_stats(player->account).slots; ++index) {
    const auto& item = initial[index];
    if (item.kind == Petal::none) {
      continue;
    }
    equip_slot(life, index, item, position, false);
  }
  space_equipped_petals(life, 0);
  resolve_mimics(life);
}
void WorldInstance::resolve_mimics(core::LifeId life) {
  std::array<PetalSlot*, active_loadout_slots> equipped{};
  for (auto& slot : petal_slots_) {
    if (slot.owner_life == life && slot.loadout_slot < equipped.size()) {
      equipped[slot.loadout_slot] = &slot;
    }
  }
  for (auto* slot : equipped) {
    if (slot == nullptr || slot->kind != Petal::mimic) {
      continue;
    }
    // Mimic copies the slot before it, wrapping from the leftmost to the
    // rightmost slot. Corruption and other Mimics are never copied.
    PetalSlot* source{};
    for (std::size_t step = 1; step < equipped.size(); ++step) {
      auto* candidate = equipped[(slot->loadout_slot + equipped.size() - step) % equipped.size()];
      if (candidate == nullptr || candidate == slot) {
        continue;
      }
      if (candidate->kind == Petal::mimic || candidate->kind == Petal::corruption ||
          candidate->kind == Petal::none) {
        continue;
      }
      source = candidate;
      break;
    }
    if (source == nullptr) {
      continue;
    }
    const auto kind = source->kind;
    const auto rarity = source->rarity;
    const auto& definition = petal_definition(kind);
    const auto& rules = definition.rarities[rarity];
    if (!rules) {
      continue;
    }
    if (slot->entity.valid()) {
      erase_entity(slot->entity);
    }
    slot->kind = kind;
    slot->name = definition.name;
    slot->rarity = rarity;
    slot->effect = definition.effect;
    slot->behavior = &petal_behavior(kind);
    slot->radius = definition.simulation_radius;
    slot->health = rules->health.value_or(1.0);
    slot->damage = rules->damage.value_or(0.0);
    slot->heal = rules->heal.value_or(0.0);
    slot->activation_seconds = rules->activation_seconds.value_or(0.0);
    slot->reload_seconds = rules->reload_seconds.value_or(0.0);
    slot->reload_duration = slot->reload_seconds;
    slot->reload_remaining = 0;
    slot->entity = {};
    slot->placed = {};
    slot->active_seconds = 0;
    if (const auto* player = players_.find_life(life)) {
      slot->entity = materialize_petal(*slot);
      record("mimic", slot->entity, life,
             store_.find(player->body) ? store_.find(player->body)->position : map_->spawn_point(),
             0, "copied", {}, player->account, life);
    }
  }
}
void WorldInstance::space_equipped_petals(core::LifeId life, double phase) {
  std::map<std::size_t, std::vector<PetalSlot*>> equipped;
  for (auto& slot : petal_slots_) {
    if (slot.owner_life == life && slot.loadout_slot < active_loadout_slots &&
        !petal_definition(slot.kind).passive) {
      equipped[slot.loadout_slot].push_back(&slot);
    }
  }
  if (equipped.empty()) return;
  std::size_t orbit_positions = 0;
  for (const auto& [index, slots] : equipped) {
    (void)index;
    const bool separate = slots.front()->kind == Petal::light ||
                          slots.front()->kind == Petal::ant_egg ||
                          slots.front()->kind == Petal::pollen;
    orbit_positions += separate ? slots.size() : 1;
  }
  const auto yin_yangs = std::count_if(petal_slots_.begin(), petal_slots_.end(), [&](const auto& slot) {
    return slot.owner_life == life && slot.kind == Petal::yin_yang && slot.copy_index == 0;
  });
  const auto minimum_layers = static_cast<std::size_t>(yin_yangs / 2 + 1);
  const auto columns = std::max<std::size_t>(1, orbit_positions / minimum_layers);
  const double step = tau / static_cast<double>(columns);
  const double initial_phase = phase;
  std::size_t orbit_index = 0;
  for (auto& [index, slots] : equipped) {
    (void)index;
    const bool separate = slots.front()->kind == Petal::light ||
                          slots.front()->kind == Petal::ant_egg ||
                          slots.front()->kind == Petal::pollen;
    for (auto* slot : slots) {
      slot->phase = std::fmod(initial_phase + step * static_cast<double>(orbit_index % columns), tau);
      if (separate) ++orbit_index;
    }
    if (!separate) ++orbit_index;
  }
}
core::EntityId WorldInstance::materialize_petal(PetalSlot& slot) {
  const auto* player = players_.find_life(slot.owner_life);
  const auto* owner = player ? store_.find(player->body) : nullptr;
  if (!owner || player->phase != sim::PlayerPhase::alive) {
    return {};
  }
  const auto position = owner->position;
  const double health = slot.health * talent_stats(player->account).petal_health;
  const auto entity = spawn_entity(EntityKind::petal, slot.name, position, slot.radius, health,
                                   player->account, slot.owner_life);
  auto& value = profiles_.at(entity);
  value.orbit = !petal_definition(slot.kind).passive;
  value.orbit_radius = value.orbit ? combat_rules_.neutral_radius : 0;
  value.orbit_phase = slot.phase;
  value.petal = slot.kind;
  value.rarity = slot.rarity;
  value.damage = slot.damage;
  value.previous_position = position;
  if (slot.behavior == nullptr) {
    slot.behavior = &petal_behavior(slot.kind);
  }
  const auto& behavior_value = *slot.behavior;
  const auto& rules = definition_for_rarity(slot.kind, slot.rarity);
  if (rules && !rules->health) {
    value.orbit = false;
    value.orbit_radius = 0;
  }
  const auto attribute = [&](std::string_view key, double fallback) {
    if (!rules) {
      return fallback;
    }
    const auto found = rules->attributes.find(std::string(key));
    return found == rules->attributes.end() ? fallback : found->second;
  };
  if (slot.kind == Petal::nazar || slot.kind == Petal::battery) {
    slot.charges = static_cast<int>(attribute("charges", 3));
  }
  switch (behavior_value.ability) {
    case PetalAbility::poison:
      value.poison_on_hit = attribute("poison_per_second", attribute("poison", 0)) *
                            behavior_value.param("hitShare", 1.0);
      value.poison_seconds = attribute("poison_duration_seconds",
                                      behavior_value.param("poisonSeconds", 3.0));
      value.slow_on_hit = behavior_value.param("slowFactor", 1.0);
      value.slow_seconds = behavior_value.param("slowSeconds", 0);
      break;
    case PetalAbility::lightning:
      value.chain_bounces = static_cast<int>(attribute("bounces", 0));
      value.chain_damage = attribute("lightning", 0);
      break;
    case PetalAbility::knockback:
      value.knockback_amount = attribute("knockback", behavior_value.param("knockback", 300));
      break;
    case PetalAbility::web:
      value.slow_on_hit = behavior_value.param("slowFactor", 1.0);
      value.slow_seconds = 0;
      break;
    case PetalAbility::armor:
      value.armor = attribute("armor", behavior_value.param("armor", 0));
      break;
    default:
      break;
  }
  if (slot.kind == Petal::bur) {
    value.armor_debuff_on_hit = std::abs(attribute("armor_debuff", 0));
    value.armor_debuff_seconds = attribute("duration", 3);
  }
  if (behavior_value.param("slowFactor", 1.0) < 1.0 &&
      behavior_value.ability == PetalAbility::contact) {
    value.slow_on_hit = behavior_value.param("slowFactor", 1.0);
    value.slow_seconds = behavior_value.param("slowSeconds", 1.0);
  }
  slot.entity = entity;
  slot.reload_remaining = 0;
  slot.swapped_reload = false;
  slot.active_seconds = 0;
  return entity;
}
void WorldInstance::break_petal(core::EntityId entity, std::string cause,
                                core::QuadTree* placement) {
  auto* value = profile(entity);
  const auto* body = store_.find(entity);
  if (!value || !body) {
    return;
  }
  record("petal-broken", entity, body->life, body->position, 0, std::move(cause));
  const auto& ability = petal_behavior(value->petal);
  if (ability.ability == PetalAbility::web && !value->native_web) {
    // Both a completed flight and destruction of the unlaunched petal deploy
    // the native ground entity. Reload begins below, after deployment.
    const auto position = body->position;
    const auto kind = value->petal;
    const auto rarity = value->rarity;
    const auto life = value->owner_life;
    const auto owner = value->owner;
    const auto* rules = definition_for_rarity(kind, rarity);
    const auto attr = [&](const char* key, double fallback) {
      if (!rules) return fallback;
      const auto found = rules->attributes.find(key);
      return found == rules->attributes.end() ? fallback : found->second;
    };
    const auto ground = spawn_ground_petal(kind, rarity, position, attr("radius", 60),
        attr("duration", 10), attr("damage_per_second_lightning", 0), life);
    if (auto* deployed = profile(ground)) deployed->owner = owner;
  }
  if (value->health <= 0 && ability.defined && ability.ability == PetalAbility::explode_on_break) {
    explode_petal(entity, *value, body->position);
  }
  if (ability.ability == PetalAbility::summon && ability.activation == PetalActivation::on_break &&
      ability.summon_kind != Mob::none && value->owner.valid()) {
    const auto position = body->position;
    const auto owner = value->owner;
    const auto life = value->owner_life;
    const auto rarity = value->rarity;
    const auto summoned = spawn_mob_near(ability.summon_kind, rarity, position,
                                         summoned_mob_radius_scale(ability.summon_kind), placement);
    if (summoned.valid()) {
      auto& minion = profiles_.at(summoned);
      minion.owner = owner;
      minion.owner_life = life;
      if (const auto* rules = definition_for_rarity(value->petal, rarity)) {
        if (const auto health = rules->attributes.find("mob_health");
            health != rules->attributes.end()) {
          minion.max_health = health->second;
        }
        if (const auto damage = rules->attributes.find("mob_damage");
            damage != rules->attributes.end()) {
          minion.damage = damage->second;
        }
      }
      minion.max_health *= talent_stats(owner).summoner;
      minion.damage *= talent_stats(owner).summoner;
      minion.health = minion.max_health;
      record("petal-summon", summoned, life, position, 1,
             std::string(mob_sid(ability.summon_kind)));
    }
  }
  for (auto& slot : petal_slots_) {
    if (slot.entity == entity) {
      slot.entity = {};
      const auto* player = players_.find_life(slot.owner_life);
      const double reload = player ? player_stats(player->life).reload_multiplier : 1;
      slot.reload_duration = slot.reload_seconds * reload;
      slot.reload_remaining = slot.reload_duration;
      slot.swapped_reload = false;
      slot.active_seconds = 0;
      break;
    }
  }
  erase_entity(entity);
}
void WorldInstance::update_knockback(double dt) {
  // Sewers Bubble bursts and isolated collision tails fit 0.992/ms damping.
  // Profiles use units/second; the recording's integral scale is 125 ms.
  constexpr double drag_scale = 124.99999999999989;
  constexpr double velocity_epsilon_seconds = 2.220446049250313e-13;
  const double retention = std::pow(0.992, dt * 1000);
  for (auto& [entity, value] : profiles_) {
    value.knockback_displacement = {};
    auto* body = store_.find(entity);
    const auto* player = value.kind == EntityKind::player && body
        ? players_.find_life(body->life) : nullptr;
    const bool portal_pull = value.portal_charging && value.portal_center && player &&
                             player->phase == sim::PlayerPhase::alive && player->controller.valid();
    if ((value.knockback == core::Vec2{} && !portal_pull) ||
        (value.kind != EntityKind::player && value.kind != EntityKind::mob &&
         value.petal != Petal::moon)) {
      continue;
    }
    if (!body || !body->alive) {
      continue;
    }
    const auto brain = mob_brains_.find(entity);
    if (value.status.burrow_until > elapsed_ ||
        (value.kind == EntityKind::player && map_->shortcut(body->position)) ||
        (brain != mob_brains_.end() &&
         (brain->second.underground || value.mob == Mob::worm)) || value.mob == Mob::sponge ||
        (value.kind == EntityKind::mob && catalog_ &&
         behavior(value.mob).mechanic("immovable", 0) != 0)) {
      value.knockback = {};
      continue;
    }
    const auto before = body->position;
    if (portal_pull) {
      // Sewers-Battery t4055092..5110: an inward kick, rotated +pi/5,
      // is 300*(1-r^2/100^2) units/s per source tick. It shares the usual
      // .992/ms inertia; a fixed-radius presentation orbit loses the overshoot.
      // Preserve recorded 25..32ms updates. Outside that cadence, substep and
      // scale by a local 30ms reference rather than making a 50ms host slower.
      const bool resample = dt > .045 || dt < .015;
      const int steps = resample ? std::max(1, static_cast<int>(std::ceil(dt / .03))) : 1;
      const double seconds = dt / steps;
      const double weight = resample ? seconds / .03 : 1;
      const double damping = std::pow(.992, seconds * 1000);
      auto force_position = value.previous_position;
      for (int step = 0; step < steps; ++step) {
        const auto inward = *value.portal_center - force_position;
        const double distance = inward.length();
        const auto direction = core::normalized_or(inward, {1, 0}, 1e-9);
        constexpr double cosine = 0.8090169943749474241;  // cos(pi/5)
        constexpr double sine = 0.5877852522924731292;    // sin(pi/5)
        const core::Vec2 pull{direction.x * cosine - direction.y * sine,
                              direction.x * sine + direction.y * cosine};
        value.knockback += pull * (300 * weight * std::max(0.0, 1 - distance * distance / 10000));
        const auto travel = value.knockback * (drag_scale * (1 - damping) / 1000);
        body->position = map_->resolve_move(body->position, travel, value.radius);
        value.knockback = value.knockback * damping;
        force_position = body->position;
      }
    } else {
      const auto travel = value.knockback * ((drag_scale - retention * drag_scale) / 1000);
      body->position = value.petal == Petal::moon ? before + travel
                         : value.kind == EntityKind::mob
                         ? map_->resolve_mob_move(before, travel, value.radius)
                         : map_->resolve_move(before, travel, value.radius);
      value.knockback = value.knockback * retention;
    }
    value.knockback_displacement = body->position - before;
    if (std::abs(value.knockback.x) < velocity_epsilon_seconds) value.knockback.x = 0;
    if (std::abs(value.knockback.y) < velocity_epsilon_seconds) value.knockback.y = 0;
  }
}
void WorldInstance::commit_mob_defeats() {
  if (!mob_defeat_handler_ || elapsed_ < next_defeat_commit_) {
    return;
  }
  while (!pending_mob_defeats_.empty()) {
    if (!mob_defeat_handler_(pending_mob_defeats_.front())) {
      next_defeat_commit_ = elapsed_ + 0.5;
      return;
    }
    pending_mob_defeats_.pop_front();
  }
}

void WorldInstance::collect_drops() {
  std::vector<core::EntityId> collected;
  for (const auto& drop : drops_) {
    auto* value = profile(drop.entity);
    if (value && value->lifetime > 0 && elapsed_ >= value->lifetime) {
      collected.push_back(drop.entity);
      continue;
    }
    if (!pickup_handler_ || !value || value->next_action_time > elapsed_) {
      continue;
    }
    for (const auto& [account, player] : players_.records()) {
      // Personal loot: a drop belongs to the life that earned it.
      if (drop.owner.valid() && drop.owner != player.life) continue;
      const auto* body = store_.find(player.body);
      if (player.phase != sim::PlayerPhase::alive || !body || !body->alive ||
          (body->position - drop.position).length() >
              combat_rules_.pickup_radius * player_stats(player.life).pickup_multiplier +
                  player_stats(player.life).pickup_bonus +
                  talent_stats(account).pickup) {
        continue;
      }
      bool committed{};
      try {
        committed = pickup_handler_(account, drop);
      } catch (const std::exception&) {
        committed = false;
      }
      if (committed) {
        record("pickup", drop.entity, player.life, drop.position, static_cast<double>(drop.count),
               drop.key, player.body, account, player.life);
        collected.push_back(drop.entity);
      } else {
        value->next_action_time = elapsed_ + 0.5;
        record("pickup-pending", drop.entity, player.life, drop.position, 0,
               "commit-not-successful", player.body, account, player.life);
      }
      // Account ordering only arbitrates contenders in the same simulation
      // tick. Durable uniqueness is enforced by the transaction handler.
      break;
    }
  }
  for (const auto entity : collected) {
    erase_entity(entity);
  }
}
void WorldInstance::update_spawn_areas() {
  if (fixture_spawned_ || !catalog_) {
    return;
  }
  if (!ecology_started_) {
    ecology_started_ = true;
  }

  if (std::ranges::none_of(spawn_slots_, [this](const auto& slot) {
        return slot.population < slot.capacity && slot.next_spawn <= elapsed_;
      })) {
    return;
  }

  rebuild_index(false);
  auto population = std::size_t{};
  for (const auto& slot : spawn_slots_) {
    population += slot.population;
  }
  for (std::size_t index = 0; index < spawn_slots_.size(); ++index) {
    auto& slot = spawn_slots_[index];
    const auto& area = *slot.area;
    if (slot.population >= slot.capacity || slot.next_spawn > elapsed_) {
      continue;
    }
    slot.next_spawn = elapsed_ + mob_respawn_seconds + area.extra_spawn_delay;
    double total = 0;
    for (const auto& mob : area.mobs) {
      total += mob.weight;
    }
    if (total <= 0) {
      continue;
    }

    while (slot.population < slot.capacity && population < maximum_ecology_mobs &&
           store_.size() < maximum_entities - maximum_drops) {
      double roll = rng_.unit(core::RngStream::ecology) * total;
      const auto choice = std::ranges::find_if(area.mobs, [&roll](const auto& mob) {
        if (roll < mob.weight) {
          return true;
        }
        roll -= mob.weight;
        return false;
      });
      if (choice == area.mobs.end()) {
        break;
      }
      if (choice->kind == Mob::none && choice->map_object == MapObjectKind::none) {
        ++slot.unsupported_spawns;
        record("spawn-unsupported", {}, {}, area.points.front(), 0,
               area.id + ":" + choice->source_sid);
        break;
      }
      const auto* definition =
          choice->map_object == MapObjectKind::none ? &catalog_->mob(choice->kind) : nullptr;
      const double rarity_roll = definition ? rng_.unit(core::RngStream::ecology) : 0;
      bool spawned = false;
      bool supported = true;
      for (int attempt = 0; attempt < 32 && !spawned; ++attempt) {
        ++slot.attempted_positions;
        const core::Vec2 position =
            area.point_spawn ? area.points.front()
                             : core::Vec2{std::lerp(area.bounds.min_x, area.bounds.max_x,
                                                    rng_.unit(core::RngStream::ecology)),
                                          std::lerp(area.bounds.min_y, area.bounds.max_y,
                                                    rng_.unit(core::RngStream::ecology))};
        double nearby_luck = 0;
        for (const auto& [account, player] : players_.records()) {
          (void)account;
          const auto* body = store_.find(player.body);
          if (player.phase == sim::PlayerPhase::alive && body &&
              (body->position - position).length() <= 3000)
            nearby_luck += 1 + player_stats(player.life).luck;
        }
        const double difficulty = area.difficulty + std::log1p(nearby_luck) / std::log(1.3);
        const std::optional<Rarity> rarity =
            definition ? choose_spawn_rarity(*definition, difficulty, rarity_roll, area)
                       : area.force_rarity.value_or(Rarity::common);
        if (!rarity) {
          ++slot.unsupported_spawns;
          record("spawn-unsupported", {}, {}, position, 0,
                 area.id + ":" + std::string(mob_sid(choice->kind)));
          supported = false;
          break;
        }
        const double radius = definition ? sample_mob_radius(choice->kind, *rarity)
                                         : map_object_radius_for_rarity(choice->map_object, *rarity);
        if (!area.contains(position) ||
            !position_available(position, radius, {}, &entity_index_, choice->kind == Mob::worm)) {
          continue;
        }
        core::EntityId entity;
        if (definition) {
          entity = spawn_mob_with_radius(choice->kind, *rarity, position, radius, &entity_index_);
        } else {
          const auto& object = map_object_definition(choice->map_object);
          const double health = object.health;
          entity =
              spawn_entity(EntityKind::mob, std::string(object.name), position, radius, health);
          auto& object_profile = profiles_.at(entity);
          object_profile.map_object = choice->map_object;
          object_profile.rarity = *rarity;
          object_profile.damage =
              object.damage * std::pow(3.0, std::min(8U, client_rarity(*rarity)));
          object_profile.armor = target_dummy_armor.at(client_rarity(*rarity));
          entity_index_.insert(entity.slot, core::aabb_around(position, radius));
        }
        auto& value = profiles_.at(entity);
        value.spawn_area = index;
        ++slot.population;
        ++slot.successful_spawns;
        if (*rarity >= Rarity::ultra) {
          ++slot.rare_spawns;
        }
        ++population;
        spawned = true;
        record("mob-spawn", entity, {}, position, client_rarity(*rarity), area.id);
        if (*rarity >= Rarity::ultra) {
          record("rare-spawn", entity, {}, position, client_rarity(*rarity), area.id);
        }
      }
      if (!spawned) {
        if (supported) ++slot.blocked_attempts;
        break;
      }
    }
  }
}

std::vector<SpawnAreaStatus> WorldInstance::spawn_area_status() const {
  std::vector<SpawnAreaStatus> result;
  result.reserve(spawn_slots_.size());
  for (const auto& slot : spawn_slots_) {
    result.push_back({slot.capacity, slot.population, slot.next_spawn, slot.attempted_positions,
                      slot.successful_spawns, slot.area->id, slot.blocked_attempts,
                      slot.unsupported_spawns, slot.rare_spawns});
  }
  return result;
}

void WorldInstance::rebuild_index(bool include_dead) const {
  entity_index_.clear();
  for (const auto& [id, value] : profiles_) {
    if (const auto* body = store_.find(id); body && (body->alive || include_dead)) {
      entity_index_.insert(id.slot, core::aabb_around(body->position, value.radius));
    }
  }
}

void WorldInstance::step(double dt) {
  if (!(dt > 0) || !std::isfinite(dt) || dt > 1.0 ||
      tick_ == std::numeric_limits<std::uint64_t>::max()) {
    throw std::invalid_argument("World step requires a bounded positive interval and tick");
  }
  ++tick_;
  interest_index_state_ = InterestIndex::unavailable;
  elapsed_ += dt;
  // Names are display-only and never change collision or combat. Apply them
  // before this tick's joins so a new player profile carries its nickname.
  for (auto& [account, next] : pending_names_) {
    names_[account] = next;
    if (const auto* player = players_.find_account(account)) {
      if (auto* value = profile(player->body)) {
        value->name = next;
      }
    }
  }
  pending_names_.clear();
  for (const auto& [account, level] : pending_levels_) levels_[account] = level;
  pending_levels_.clear();
  for (const auto& [account, talents] : pending_talents_) {
    if (talents_[account] == talents) continue;
    const auto previous_effects = talent_stats(account);
    talents_[account] = talents;
    if (const auto* player = players_.find_account(account);
        player && player->phase == sim::PlayerPhase::alive) {
      const auto life = player->life;
      const auto effects = talent_stats(account);
      const double next_reload = player_stats(life).reload_multiplier * effects.reload / previous_effects.reload;
      for (auto& [entity, value] : profiles_) {
        (void)entity;
        if (value.kind == EntityKind::mob && value.owner_life == life) {
          const double multiplier = effects.summoner / previous_effects.summoner;
          value.max_health *= multiplier;
          value.health *= multiplier;
          value.damage *= multiplier;
        }
      }
      std::vector<core::EntityId> removed;
      for (auto& slot : petal_slots_) {
        if (slot.owner_life != life) continue;
        const unsigned copies = petal_behavior(slot.kind).ability == PetalAbility::multi_projectile
            ? 1 : petal_copies(life, slot.kind, slot.rarity, slot.loadout_slot);
        if (slot.loadout_slot >= effects.slots || slot.copy_index >= copies) {
          removed.push_back(slot.entity);
          continue;
        }
        slot.copies = copies;
        if (slot.reload_remaining > 0 && slot.reload_duration > 0) {
          const double remaining = slot.reload_remaining / slot.reload_duration;
          slot.reload_duration = slot.reload_seconds * next_reload;
          if (slot.swapped_reload)
            slot.reload_duration = std::max(effects.swap_reload_seconds, slot.reload_duration);
          slot.reload_remaining = slot.reload_duration * remaining;
        }
        // Root uses this clock for fixed two-second armor growth, independently
        // of its sprite reload and Reload talent.
        if (slot.kind != Petal::root && slot.attack_timer > elapsed_)
          slot.attack_timer = elapsed_ + (slot.attack_timer - elapsed_) * effects.reload / previous_effects.reload;
        if (auto* petal = profile(slot.entity)) {
          const double fraction = petal->max_health > 0 ? petal->health / petal->max_health : 0;
          petal->max_health = slot.health * effects.petal_health;
          petal->health = petal->max_health * fraction;
        }
      }
      for (const auto entity : removed) erase_entity(entity);
      std::erase_if(petal_slots_, [&](const auto& slot) {
        if (slot.owner_life != life) return false;
        const unsigned copies = petal_behavior(slot.kind).ability == PetalAbility::multi_projectile
            ? 1 : petal_copies(life, slot.kind, slot.rarity, slot.loadout_slot);
        return slot.loadout_slot >= effects.slots || slot.copy_index >= copies;
      });
      const auto* saved = loadout(account);
      const auto* body = store_.find(player->body);
      if (saved && body) {
        const auto position = body->position;
        for (std::size_t index = 0; index < effects.slots; ++index) {
          const auto item = (*saved)[index];
          if (item.kind == Petal::none) continue;
          const unsigned copies = petal_behavior(item.kind).ability == PetalAbility::multi_projectile
              ? 1 : petal_copies(life, item.kind, item.rarity, index);
          for (unsigned copy = 0; copy < copies; ++copy) {
            if (std::ranges::any_of(petal_slots_, [&](const auto& slot) {
              return slot.owner_life == life && slot.loadout_slot == index && slot.copy_index == copy;
            })) continue;
            spawn_petal_from_catalog(life, item.kind, item.rarity, position,
                                     combat_rules_.neutral_radius, 0);
            auto& slot = petal_slots_.back();
            slot.loadout_slot = index;
            slot.copy_index = copy;
            slot.copies = copies;
          }
        }
        space_equipped_petals(life, 0);
      }
      recompute_player_stats(life);
    }
  }
  pending_talents_.clear();
  // Apply committed account loadouts at a tick boundary; unchanged slots keep
  // their health/reload timers, so swapping cannot heal unrelated petals.
  for (const auto& [account, next] : pending_loadouts_) {
    const auto* player = players_.find_account(account);
    const auto* body = player ? store_.find(player->body) : nullptr;
    if (player && body && player->phase == sim::PlayerPhase::alive) {
      const auto position = body->position;
      std::optional<double> phase;
      for (std::size_t index = 0; index < talent_stats(account).slots; ++index) {
        const auto found =
            std::find_if(petal_slots_.begin(), petal_slots_.end(), [&](const auto& slot) {
              return slot.owner_life == player->life && slot.loadout_slot == index;
            });
        if (!phase && found != petal_slots_.end()) {
          phase = found->phase;
        }
        if (found != petal_slots_.end() && found->kind == next[index].kind &&
            found->rarity == next[index].rarity) {
          continue;
        }
        std::vector<core::EntityId> removed;
        for (const auto& slot : petal_slots_) {
          if (slot.owner_life == player->life && slot.loadout_slot == index) removed.push_back(slot.entity);
        }
        for (const auto entity : removed) {
          const auto* value = profile(entity);
          if (value && petal_behavior(value->petal).ability == PetalAbility::web &&
              !value->native_web) {
            break_petal(entity, "web-unequipped");
          } else {
            erase_entity(entity);
          }
        }
        std::erase_if(petal_slots_, [&](const auto& slot) {
          return slot.owner_life == player->life && slot.loadout_slot == index;
        });
        if (next[index].kind != Petal::none) equip_slot(player->life, index, next[index], position, true);
      }
      space_equipped_petals(player->life, phase.value_or(0));
      resolve_mimics(player->life);
    }
    loadouts_[account] = next;
  }
  pending_loadouts_.clear();
  while (!join_queue_.empty()) {
    const auto entry = join_queue_.front();
    join_queue_.pop_front();
    apply_join(entry);
  }
  while (!leave_queue_.empty()) {
    const auto entry = leave_queue_.front();
    leave_queue_.pop_front();
    apply_leave(entry);
  }
  while (!expire_queue_.empty()) {
    const auto account = expire_queue_.front();
    expire_queue_.pop_front();
    expire_account(account);
  }
  remove_orphans();
  if (fixture_requested_) {
    const auto requested = std::move(*fixture_requested_);
    fixture_requested_.reset();
    apply_fixture(requested);
  }
  while (!kill_queue_.empty()) {
    const auto life = kill_queue_.front();
    kill_queue_.pop_front();
    apply_death(life);
  }
  for (const auto& [connection, life] : respawn_queue_) {
    apply_respawn({connection, life});
  }
  respawn_queue_.clear();
  for (auto& [entity, value] : profiles_) {
    if (const auto* body = store_.find(entity)) {
      value.previous_position = body->position;
    }
  }
  // Continuous Web contact is recomputed before either flowers or mobs move;
  // expired/removed webs leave no artificial residual slowing duration.
  refresh_web_slow();
  std::set<core::ConnectionId> advanced_inputs;
  for (const auto& [connection, entry] : input_queue_) {
    if (apply_input(entry, dt)) advanced_inputs.insert(connection);
  }
  input_queue_.clear();
  for (const auto& [account, player] : players_.records()) {
    (void)account;
    if (player.phase != sim::PlayerPhase::alive || !player.controller.valid() ||
        !player.lastInputSequence || player.aimDistance <= 1e-3 ||
        advanced_inputs.contains(player.controller)) continue;
    const sim::PlayerInput held{player.lastInputSequence, 0, player.aimAngle, player.aimDistance};
    (void)apply_input({player.controller, player.life, held}, dt, true);
  }
  update_knockback(dt);
  update_statuses(dt);
  update_mana(dt);
  update_petals(dt);
  while (!rescue_queue_.empty()) {
    const auto request = rescue_queue_.front();
    rescue_queue_.pop_front();
    const auto* rescuer = players_.find_connection(request.rescuer);
    if (rescuer && rescuer->life == request.rescuer_life) {
      (void)rescue_player(request.rescuer_life, request.target_life, 5, request.cooldown);
    }
  }
  update_mobs(dt);
  update_projectiles(dt);
  update_ground_petals(dt);
  update_checkpoints();
  resolve_contacts(dt);
  apply_health_changes();
  settle_deaths();
  commit_mob_defeats();
  collect_drops();
  update_spawn_areas();
  // Most ticks and unobserved maps do not publish. Build the post-step
  // index only on the first interest query for this tick.
  interest_index_state_ = InterestIndex::pending;
  std::erase_if(last_damage_, [this](const auto& entry) { return !store_.find(entry.first); });
  std::erase_if(contributions_, [this](const auto& entry) { return !store_.find(entry.first); });
}

std::optional<WorldEntityView> WorldInstance::view(core::EntityId id) const {
  const auto* body = store_.find(id);
  const auto* value = profile(id);
  if (!body || !value ||
      (value->kind == EntityKind::petal && petal_definition(value->petal).passive)) {
    return std::nullopt;
  }
  const auto* player = value->kind == EntityKind::player ? players_.find_life(body->life) : nullptr;
  const bool attached = value->projectile_attached && store_.find(value->projectile_source);
  std::uint8_t mob_state{};
  core::EntityId segment_leader;
  const auto brain = mob_brains_.find(id);
  const bool underground =
      value->status.burrow_until > elapsed_ || (player && map_->shortcut(body->position)) ||
      (brain != mob_brains_.end() ? brain->second.underground : value->mob == Mob::worm);
  if (brain != mob_brains_.end()) {
    segment_leader = brain->second.leader;
    mob_state = static_cast<std::uint8_t>((brain->second.aggro ? 1 : 0) |
        (brain->second.lay_pause_until > elapsed_ || brain->second.defensive ? 2 : 0));
  }
  const auto talent = value->kind == EntityKind::player ? talent_stats(value->owner) : TalentEffects{};
  const auto ready = second_chance_ready_.find(value->owner);
  const double second_chance_cooldown = value->kind == EntityKind::player &&
          ready != second_chance_ready_.end() && talent.second_chance_seconds > 0
      ? std::max(0.0, ready->second - elapsed_) : 0;
  return WorldEntityView{body->id,
                         body->life,
                         value->kind,
                         value->name,
                         body->position,
                         attached
                             ? value->native_projectile_type == 3
                                   ? core::Vec2{1, 0}
                                   : core::normalized_or(value->projectile_offset, {1, 0}, 1e-9)
                             : body->facing,
                         value->display_radius,
                         value->health,
                         value->max_health,
                         body->alive,
                         value->owner,
                         value->petal,
                         value->mob,
                         value->rarity,
                         value->owner_life,
                         value->radius,
                         player && player->attack,
                         player && player->defend,
                         value->map_object,
                         elapsed_ < value->status.second_chance_until,
                         player ? flower_appearance(body->life) | (value->portal_charging ? 32u : 0u) : 0,
                         value->native_projectile_type,
                         value->projectile_source,
                         value->status.shield,
                         value->native_web,
                         static_cast<std::uint16_t>((value->status.poisoned(elapsed_) ? 1 : 0) |
                                                   (underground ? 8 : 0) |
                                                   (elapsed_ < value->status.second_chance_until
                                                        ? 32 : 0)),
                         attached,
                         value->projectile_offset,
                         mob_state,
                         segment_leader,
                         value->kind == EntityKind::mob &&
                             (value->segment || (catalog_ &&
                              catalog_->mob_behavior(value->mob).segment_body != Mob::none)),
                         talent.second_chance_seconds > 0
                             ? std::max(0.0, value->status.second_chance_until - elapsed_) : 0,
                         talent.second_chance_seconds,
                         second_chance_cooldown,
                         talent.second_chance_cooldown};
}
std::vector<PetalStateView> WorldInstance::petal_states() const {
  std::vector<PetalStateView> result;
  for (const auto& slot : petal_slots_) {
    result.push_back({slot.owner_life, slot.entity, slot.name, slot.kind, slot.phase,
                      slot.reload_remaining, slot.reload_seconds, slot.loadout_slot});
  }
  return result;
}
std::array<PetalSlotStatus, active_loadout_slots>
WorldInstance::petal_slot_status(core::LifeId life) const {
  std::array<PetalSlotStatus, active_loadout_slots> status{};
  const auto* root = active_root(life);
  const bool suppressed = petals_disabled(life);
  for (const auto& slot : petal_slots_) {
    if (slot.owner_life != life || slot.loadout_slot >= status.size()) {
      continue;
    }
    auto& current = status[slot.loadout_slot];
    if (&slot == root) {
      current.counter = static_cast<std::uint32_t>(std::max(0, slot.charges));
    }
    if (const auto* petal = profile(slot.entity)) {
      current.health_fraction = petal->health / petal->max_health;
      if (slot.kind == Petal::battery || slot.kind == Petal::nazar) {
        const auto* rules = definition_for_rarity(slot.kind, slot.rarity);
        const auto maximum = rules && rules->attributes.contains("charges")
            ? rules->attributes.at("charges") : 3;
        current.health_fraction = std::clamp(slot.charges / std::max(1.0, maximum), 0.0, 1.0);
      }
      if ((slot.kind == Petal::totem || slot.kind == Petal::sponge) &&
          petal_enabled(slot) && !suppressed) {
        current.counter = static_cast<std::uint32_t>(std::clamp(
            std::round(petal->petal_counter), 0.0,
            static_cast<double>(std::numeric_limits<std::uint32_t>::max() - 1)));
      }
    } else if (slot.reload_duration > 0) {
      current.recharge_progress = 1 - slot.reload_remaining / slot.reload_duration;
      if (slot.kind == Petal::battery || slot.kind == Petal::nazar) {
        current.health_fraction = 0;
      }
    }
    // Both redundant Unstackable copies and ordinary suppression stay fully
    // dark. The native cross is reserved for Super+ mob special attacks.
    if (!petal_enabled(slot) || suppressed) current.recharge_progress = 0;
  }
  return status;
}
std::vector<WorldEntityView> WorldInstance::visible_entities() const {
  std::vector<WorldEntityView> result;
  for (const auto& body : store_.snapshot()) {
    const auto value = view(body.id);
    if (value) {
      result.push_back(*value);
    }
  }
  std::sort(result.begin(), result.end(),
            [](const auto& left, const auto& right) { return left.id < right.id; });
  return result;
}
std::vector<WorldEntityView> WorldInstance::entities_in_interest(core::Vec2 center,
                                                                 double radius) const {
  const auto bounds = core::aabb_around(center, radius);
  if (!bounds.valid()) {
    throw std::invalid_argument("Invalid interest region");
  }
  std::vector<core::EntityId> selected;
  std::set<core::EntityId> walked_segments;
  const auto consider = [&](const sim::Body& body) {
    const auto* value = profile(body.id);
    if (!value || (body.position - center).length() > radius + value->display_radius) {
      return;
    }
    selected.push_back(body.id);
    // A visible tail can cross the view boundary while its previous segment
    // is outside it. Retain the whole reference path for the native renderer.
    if (value->segment) {
      auto segment = body.id;
      while (walked_segments.insert(segment).second) {
        const auto brain = mob_brains_.find(segment);
        if (brain == mob_brains_.end() || !store_.find(brain->second.leader)) break;
        segment = brain->second.leader;
        selected.push_back(segment);
      }
    }
    if (value->projectile_attached && store_.find(value->projectile_source)) {
      selected.push_back(value->projectile_source);
    }
    if (value->kind == EntityKind::petal || value->kind == EntityKind::projectile) {
      if (const auto* owner = players_.find_life(value->owner_life); owner && owner->body.valid()) {
        selected.push_back(owner->body);
      }
    }
  };
  if (interest_index_state_ == InterestIndex::pending) {
    rebuild_index(true);
    interest_index_state_ = InterestIndex::current;
  }
  if (interest_index_state_ == InterestIndex::current && bounds.intersects(entity_index_.bounds())) {
    std::vector<std::size_t> slots;
    entity_index_.query(bounds, slots);
    selected.reserve(slots.size());
    for (const auto slot : slots) {
      if (const auto* body = store_.find_slot(slot)) {
        consider(*body);
      }
    }
  } else {
    store_.for_each(consider);
  }
  std::sort(selected.begin(), selected.end());
  selected.erase(std::unique(selected.begin(), selected.end()), selected.end());
  std::vector<WorldEntityView> result;
  result.reserve(selected.size());
  for (const auto id : selected) {
    if (auto entity = view(id)) {
      result.push_back(std::move(*entity));
    }
  }
  return result;
}
const EntityProfile* WorldInstance::profile(core::EntityId id) const {
  const auto found = profiles_.find(id);
  return found == profiles_.end() ? nullptr : &found->second;
}
EntityProfile* WorldInstance::profile(core::EntityId id) {
  const auto found = profiles_.find(id);
  return found == profiles_.end() ? nullptr : &found->second;
}
core::EntityId WorldInstance::spawn_entity(EntityKind kind, std::string name, core::Vec2 position,
                                           double radius, double health, core::AccountId owner,
                                           core::LifeId owner_life) {
  if (!position.finite() || !(radius > 0) || !(health >= 0) || !std::isfinite(radius) ||
      !std::isfinite(health) || store_.size() >= maximum_entities) {
    throw std::invalid_argument("Invalid or saturated world entity spawn");
  }
  const auto entity = store_.insert(owner_life.valid() ? owner_life : lives_.next(), position);
  interest_index_state_ = InterestIndex::unavailable;
  EntityProfile value;
  value.kind = kind;
  value.name = std::move(name);
  value.radius = radius;
  value.display_radius = radius;
  value.health = health;
  value.max_health = health;
  value.owner = owner;
  value.owner_life = owner_life;
  value.previous_position = position;
  profiles_[entity] = std::move(value);
  if (owner_life.valid()) {
    lives_.observe(owner_life);
  }
  return entity;
}
core::EntityId WorldInstance::spawn_mob(Mob kind, core::Vec2 position, double radius,
                                        double health) {
  if (map_->shortcut(position)) {
    throw std::invalid_argument("Mobs cannot spawn in a shortcut");
  }
  const auto& definition = mob_definition(kind);
  const auto& first = definition.rarities[Rarity::common];
  const auto entity = spawn_entity(EntityKind::mob, definition.name, position, radius, health);
  auto& value = profiles_.at(entity);
  value.mob = definition.kind;
  value.damage = first && first->damage ? *first->damage : 0.0;
  if (first && first->attributes.contains("damage_lightning")) {
    value.damage = first->attributes.at("damage_lightning");
  }
  value.armor = first && first->armor ? *first->armor : 0.0;
  value.speed = definition.ai == MobAI::stationary ? 0.0 : combat_rules_.mob_speed;
  value.aggro_radius = combat_rules_.mob_aggro_radius;
  return entity;
}
core::EntityId WorldInstance::spawn_mob_from_catalog(Mob kind, Rarity rarity, core::Vec2 position) {
  return spawn_mob_with_radius(kind, rarity, position, sample_mob_radius(kind, rarity));
}
double WorldInstance::sample_mob_radius(Mob kind, Rarity rarity, double scale) {
  const auto& definition = mob_definition(kind);
  if (!definition.rarities[rarity]) {
    throw std::invalid_argument("Mob rarity is not present in the catalog: " +
                                std::string(mob_sid(kind)));
  }
  const double common_radius =
      definition.simulation_radius_min == definition.simulation_radius_max
          ? definition.simulation_radius
          : std::lerp(definition.simulation_radius_min, definition.simulation_radius_max,
                      rng_.unit(core::RngStream::ecology));
  return radius_for_rarity(common_radius, rarity) * scale;
}
core::EntityId WorldInstance::spawn_mob_with_radius(Mob kind, Rarity rarity, core::Vec2 position,
                                                    double radius, core::QuadTree* index) {
  const auto& definition = mob_definition(kind);
  if (!definition.rarities[rarity]) {
    throw std::invalid_argument("Mob rarity is not present in the catalog: " +
                                std::string(mob_sid(kind)));
  }
  const auto& rules = *definition.rarities[rarity];
  const double health = rules.health.value_or(1.0);
  const auto entity = spawn_mob(kind, position, radius, health);
  if (index) {
    index->insert(entity.slot, core::aabb_around(position, radius));
  }
  auto& value = profiles_.at(entity);
  value.rarity = rarity;
  value.damage = rules.damage.value_or(0.0);
  if (rules.attributes.contains("damage_lightning")) {
    value.damage = rules.attributes.at("damage_lightning");
  }
  value.armor = rules.armor.value_or(0.0);
  if (kind == Mob::shell) {
    value.status.shield = value.status.shield_max = health;
  }
  const auto& behavior_value = catalog_->mob_behavior(kind);
  if (behavior_value.defined) {
    if (behavior_value.mechanic("noContactDamage", 0) != 0) value.damage = 0;
    if (behavior_value.defends(MobDefenseKind::evasion)) {
      value.evasion = std::clamp(behavior_value.mechanic("evasion", 0.9), 0.0, 1.0);
    }
    value.invisible = behavior_value.defends(MobDefenseKind::invisible);
    if (behavior_value.defends(MobDefenseKind::immune_poison) ||
        behavior_value.defends(MobDefenseKind::immune_lightning)) {
      value.evasion = value.evasion;
    }
    const bool poison_contact = behavior_value.ability(MobAbilityKind::poison_contact) != nullptr ||
                                behavior_value.ability(MobAbilityKind::poison_aura) != nullptr;
    if (poison_contact) {
      double per_second = 0;
      if (const auto found = rules.attributes.find("poison_per_second");
          found != rules.attributes.end()) {
        per_second = found->second;
      } else if (const auto legacy_poison = rules.attributes.find("poison");
                 legacy_poison != rules.attributes.end()) {
        per_second = legacy_poison->second / 3.0;
      }
      if (per_second > 0) {
        value.poison_on_hit = per_second;
        const auto duration = rules.attributes.find("poison_duration_seconds");
        value.poison_seconds = duration == rules.attributes.end() ? 3.0 : duration->second;
      }
    }
    if (behavior_value.segment_body != Mob::none && behavior_value.segment_count > 1) {
      core::EntityId leader = entity;
      const core::Vec2 spacing{radius * 2 + 0.01, 0};
      // Body segments have no catalogue stat rows (status: missing); they
      // inherit the head's complete health, damage and armor instead.
      const double segment_health = std::max(1.0, value.max_health);
      for (int part = 1; part < behavior_value.segment_count; ++part) {
        const auto segment_position =
            free_near(position - spacing * static_cast<double>(part), radius, {}, index);
        if (!segment_position) {
          break;
        }
        const auto segment =
            spawn_mob(behavior_value.segment_body, *segment_position, radius, segment_health);
        if (index) {
          index->insert(segment.slot, core::aabb_around(*segment_position, radius));
        }
        {
          auto& segment_profile = profiles_.at(segment);
          segment_profile.rarity = rarity;
          segment_profile.damage = value.damage;
          segment_profile.armor = value.armor;
          segment_profile.invisible = value.invisible;
          segment_profile.segment = true;
          if (kind == Mob::leech) segment_profile.health_owner = entity;
        }
        auto& brain = mob_brains_[segment];
        brain.behavior = &catalog_->mob_behavior(behavior_value.segment_body);
        brain.leader = leader;
        brain.follow_distance = radius * 2 + 0.01;
        brain.home = *segment_position;
        brain.attack_timer = elapsed_ + 0.6;
        leader = segment;
        record("mob-segment", segment, {}, position, static_cast<double>(part), "segment");
      }
    }
  }
  return entity;
}
core::EntityId WorldInstance::spawn_petal(core::LifeId owner_life, Petal kind, core::Vec2 position,
                                          double radius, double health, double orbit_radius,
                                          double orbit_phase) {
  const auto& definition = petal_definition(kind);
  if (!owner_life.valid() || !(orbit_radius >= 0) || !std::isfinite(orbit_phase) || !(radius > 0) ||
      !(health > 0) || !position.finite()) {
    throw std::invalid_argument("Invalid petal spawn");
  }
  const auto& first = definition.rarities[Rarity::common];
  PetalSlot slot;
  slot.owner_life = owner_life;
  slot.name = definition.name;
  slot.kind = definition.kind;
  slot.effect = definition.effect;
  slot.radius = radius;
  slot.health = health;
  slot.damage = first && first->damage ? *first->damage : 0.0;
  slot.heal = first && first->heal ? *first->heal : 0.0;
  slot.activation_seconds = first && first->activation_seconds ? *first->activation_seconds : 0.0;
  slot.phase = orbit_phase;
  slot.reload_seconds = first && first->reload_seconds ? *first->reload_seconds : 0.0;
  slot.behavior = &petal_behavior(kind);
  const auto entity = materialize_petal(slot);
  if (!entity.valid()) {
    throw std::invalid_argument("Petal owner is not alive");
  }
  profiles_.at(entity).orbit_radius = orbit_radius;
  petal_slots_.push_back(std::move(slot));
  return entity;
}
core::EntityId WorldInstance::spawn_petal_from_catalog(core::LifeId owner_life, Petal kind,
                                                       Rarity rarity, core::Vec2 position,
                                                       double orbit_radius, double orbit_phase) {
  const auto& definition = petal_definition(kind);
  if (!definition.rarities[rarity]) {
    throw std::invalid_argument("Petal rarity is not present in the catalog: " +
                                std::string(petal_sid(kind)));
  }
  const auto& rules = *definition.rarities[rarity];
  const double health = rules.health.value_or(1.0);
  const auto entity = spawn_petal(owner_life, kind, position, definition.simulation_radius, health,
                                  orbit_radius, orbit_phase);
  auto& slot = petal_slots_.back();
  slot.rarity = rarity;
  slot.damage = rules.damage.value_or(0.0);
  slot.heal = rules.heal.value_or(0.0);
  slot.activation_seconds = rules.activation_seconds.value_or(0.0);
  slot.reload_seconds = rules.reload_seconds.value_or(0.0);
  profiles_.at(entity).damage = slot.damage;
  profiles_.at(entity).rarity = rarity;
  if (!rules.health) {
    profiles_.at(entity).orbit = false;
    profiles_.at(entity).orbit_radius = 0;
  }
  if (kind == Petal::wax) {
    if (const auto found = rules.attributes.find("radius"); found != rules.attributes.end()) {
      slot.radius = found->second;
      profiles_.at(entity).radius = found->second;
    }
  }
  {
    auto& value = profiles_.at(entity);
    const auto& behavior_value = *slot.behavior;
    const auto& row = slot.rarity;
    (void)row;
    const auto* effective_rules = definition_for_rarity(kind, rarity);
    const auto attribute = [&](std::string_view key, double fallback) {
      if (effective_rules == nullptr) {
        return fallback;
      }
      const auto found = effective_rules->attributes.find(std::string(key));
      return found == effective_rules->attributes.end() ? fallback : found->second;
    };
    if (kind == Petal::bur) {
      value.armor_debuff_on_hit = std::abs(attribute("armor_debuff", -4));
      value.armor_debuff_seconds = attribute("duration", 3);
    }
    if (behavior_value.ability == PetalAbility::poison) {
      value.poison_on_hit =
          attribute("poison_per_second", attribute("poison", value.poison_on_hit)) *
          behavior_value.param("hitShare", 1.0);
      value.poison_seconds = attribute("poison_duration_seconds",
                                      behavior_value.param("poisonSeconds", 3.0));
    } else if (behavior_value.ability == PetalAbility::lightning) {
      value.chain_bounces = static_cast<int>(attribute("bounces", value.chain_bounces));
      value.chain_damage = attribute("lightning", value.chain_damage);
    } else if (behavior_value.ability == PetalAbility::armor) {
      value.armor = attribute("armor", value.armor);
    }
  }
  return entity;
}
core::EntityId WorldInstance::spawn_drop(Petal kind, Rarity rarity, core::Vec2 position,
                                         core::LifeId owner) {
  const auto& definition = petal_definition(kind);
  (void)client_rarity(rarity);
  if (drops_.size() >= maximum_drops || !position.finite() ||
      drop_sequence_ == std::numeric_limits<std::uint64_t>::max()) {
    throw std::invalid_argument("Invalid or saturated world drop");
  }
  const auto entity = spawn_entity(EntityKind::drop, definition.name, position, 12, 1, {}, owner);
  auto& value = profiles_.at(entity);
  value.rarity = rarity;
  value.petal = definition.kind;
  // Leave time for the native arrival animation before proximity collection.
  // A drop created by settle_deaths must survive this tick's pickup phase.
  value.next_action_time = elapsed_ + 0.3;
  const auto key =
      drop_epoch_ + ":" + std::to_string(id_.value()) + ":drop:" + std::to_string(++drop_sequence_);
  drops_.push_back({entity, value.name, rarity, position, owner, key, kind, 1});
  return entity;
}
bool WorldInstance::erase_entity(core::EntityId entity) {
  release_petal_effects(entity);
  if (!store_.erase(entity)) {
    return false;
  }
  // A Silverfish can die during this tick's contact pass. Release its Garbage
  // before projecting the snapshot so field44 never names a deleted carrier.
  for (auto& [child, value] : profiles_) {
    if (value.kind == EntityKind::mob && value.mob == Mob::garbage &&
        value.projectile_attached && value.projectile_source == entity) {
      value.projectile_attached = false;
      value.projectile_source = {};
      value.projectile_offset = {};
      if (const auto brain = mob_brains_.find(child); brain != mob_brains_.end()) {
        brain->second.carrier = {};
      }
    }
  }
  mob_brains_.erase(entity);
  interest_index_state_ = InterestIndex::unavailable;
  if (const auto found = profiles_.find(entity); found != profiles_.end()) {
    const auto& value = found->second;
    if (value.spawn_area) {
      auto& slot = spawn_slots_.at(*value.spawn_area);
      --slot.population;
      slot.next_spawn =
          std::max(slot.next_spawn, elapsed_ + mob_respawn_seconds + slot.area->extra_spawn_delay);
    }
    profiles_.erase(found);
  }
  std::erase_if(drops_, [entity](const auto& drop) { return drop.entity == entity; });
  return true;
}
void WorldInstance::ensure_dev_fixture(core::Vec2 spawn) {
  if (fixture_spawned_) {
    return;
  }
  fixture_spawned_ = true;
  spawn_mob(Mob::rock, spawn + core::Vec2{320, 0}, mob_radius, 75);
  const auto ladybug = spawn_mob(Mob::ladybug, spawn + core::Vec2{-260, 260}, mob_radius, 60);
  const auto ant = spawn_mob(Mob::ant_baby, spawn + core::Vec2{0, -320}, 24, 25);
  // G2 retains its static display fixture. The arena and death fixtures
  // separately exercise active pursuit.
  profiles_.at(ladybug).speed = 0;
  profiles_.at(ant).speed = 0;
  const auto missile =
      spawn_entity(EntityKind::projectile, "Missile", spawn + core::Vec2{120, 120}, 10, 2);
  profiles_.at(missile).petal = Petal::missile;
  spawn_drop(Petal::light, Rarity::unusual, spawn + core::Vec2{0, 180});
}
void WorldInstance::apply_fixture(std::string_view name) {
  if (name == "default") {
    ensure_dev_fixture(map_->spawn_point());
    return;
  }
  fixture_spawned_ = true;
  std::vector<core::EntityId> removed;
  for (const auto& [entity, value] : profiles_) {
    if (value.kind != EntityKind::player) {
      removed.push_back(entity);
    }
  }
  for (const auto entity : removed) {
    erase_entity(entity);
  }
  petal_slots_.clear();
  contributions_.clear();
  last_damage_.clear();
  const auto fixture_point = [this, name](core::Vec2 origin) {
    const auto clear = [this, name](core::Vec2 point) {
      const auto target_offset = name == "orbit" ? 120.0 : 150.0;
      return !map_->blocked(point, player_radius) &&
             ((name != "target" && name != "orbit") ||
              !map_->blocked(point + core::Vec2{target_offset, 0}, 30)) &&
             std::none_of(map_->warps().begin(), map_->warps().end(), [&](const auto& warp) {
               return warp.kind == "warp" && !warp.map.empty() && warp.contains(point);
             });
    };
    if (clear(origin)) {
      return origin;
    }
    // Sewers and Factory spawn inside their return portals. A dev scene keeps
    // the current life, so move it clear of triggers with room for its target.
    for (unsigned ring = 1; ring <= 32; ++ring) {
      for (unsigned angle = 0; angle < 32; ++angle) {
        const auto point =
            origin +
            core::Vec2{std::cos(tau * angle / 32), std::sin(tau * angle / 32)} * (ring * 64.0);
        if (clear(point)) {
          return point;
        }
      }
    }
    throw std::runtime_error("No clear developer fixture position");
  };
  const auto spawn = fixture_point(map_->spawn_point());
  unsigned player_index{};
  for (const auto& [account, player] : players_.records()) {
    (void)account;
    auto* body = store_.find(player.body);
    if (!body || player.phase != sim::PlayerPhase::alive) {
      continue;
    }
    const auto offset = static_cast<double>(player_index++) * 64;
    const auto preferred = name == "wall" && map_->map_id() == "garden"
                               ? core::Vec2{20736, 22360}
                               : spawn + core::Vec2{offset, 0};
    body->position = fixture_point(preferred);
    auto* value = profile(player.body);
    value->health = value->max_health;
    value->knockback = {};
    if (name != "death" && name != "wall" && name != "recorded-native" &&
        name != "recorded-ocean-jungle" &&
        name != "recorded-dandelion" && name != "recorded-dandelion-death" &&
        name != "recorded-poison-contact" && name != "recorded-worm") {
      equip_initial_petals(player.life);
    }
  }
  if (name == "arena") {
    spawn_mob(Mob::rock, spawn + core::Vec2{160, 0}, 30, 60);
    spawn_mob(Mob::ladybug, spawn + core::Vec2{420, 140}, 30, 60);
  } else if (name == "flower-mobs") {
    // Exercise the original mob renderers that also consume flower state.
    const Mob kinds[]{Mob::mecha_flower, Mob::gambler, Mob::titan, Mob::ghost};
    for (std::size_t index = 0; index < std::size(kinds); ++index) {
      const core::Vec2 offset{index < 2 ? -160.0 : 160.0, index % 2 ? 160.0 : -160.0};
      const auto target = spawn_mob(kinds[index], spawn + offset, 30, 10000);
      profiles_.at(target).damage = 0;
      profiles_.at(target).speed = 0;
    }
  } else if (name == "recorded-sewers-battery") {
    // Keep the equipped loadout and exercise real body-contact discharges in
    // the original client. Guaranteed physical evasion must not absorb lightning.
    const auto fly = spawn_mob_from_catalog(Mob::fly, Rarity::common,
                                            spawn + core::Vec2{150, 0});
    auto& source = profiles_.at(fly);
    source.health = source.max_health = 100000;
    source.damage = 1;
    source.evasion = 1;
    source.status.shock_until = elapsed_ + 3600;
    for (const auto& [account, player] : players_.records()) {
      (void)account;
      if (player.phase != sim::PlayerPhase::alive) continue;
      auto& flower = profiles_.at(player.body);
      flower.health = flower.max_health = 10000;
    }
  } else if (name == "recorded-dandelion" || name == "recorded-dandelion-death") {
    const auto plant = spawn_mob_from_catalog(Mob::dandelion, Rarity::rare,
                                               spawn + core::Vec2{220, 0});
    profiles_.at(plant).health = profiles_.at(plant).max_health =
        name == "recorded-dandelion-death" ? 1 : 1000;
    profiles_.at(plant).damage = 0;
    for (const auto& [account, player] : players_.records()) {
      (void)account;
      if (player.phase != sim::PlayerPhase::alive) continue;
      auto& flower = profiles_.at(player.body);
      flower.health = flower.max_health = 10000;
      spawn_petal_from_catalog(player.life, Petal::basic, Rarity::common,
                               store_.find(player.body)->position, 58, 0);
    }
  } else if (name == "disabled-petals") {
    for (const auto& [account, player] : players_.records()) {
      (void)account;
      if (player.phase == sim::PlayerPhase::alive) {
        profiles_.at(player.body).status.burrow_until = elapsed_ + 3;
      }
    }
  } else if (name == "recorded-worm") {
    const auto worm = spawn_mob_from_catalog(Mob::worm, Rarity::rare,
                                             spawn + core::Vec2{220, 0});
    profiles_.at(worm).damage = 0;
    for (const auto& [account, player] : players_.records()) {
      (void)account;
      if (player.phase != sim::PlayerPhase::alive) continue;
      profiles_.at(player.body).health = profiles_.at(player.body).max_health = 10000;
    }
  } else if (name == "recorded-poison-contact") {
    // The fixture supplies a real Spider and the original player input makes
    // contact; combat applies poison and its native tint through normal status.
    const auto spider = spawn_mob_from_catalog(Mob::spider, Rarity::common,
                                                spawn + core::Vec2{150, 0});
    auto& source = profiles_.at(spider);
    source.damage = 1;
    source.status.shock_until = elapsed_ + 30;
    for (const auto& [account, player] : players_.records()) {
      (void)account;
      if (player.phase != sim::PlayerPhase::alive) continue;
      auto& flower = profiles_.at(player.body);
      flower.health = flower.max_health = 10000;
    }
  } else if (name == "recorded-ocean-jungle") {
    const Mob kinds[]{Mob::mantis, Mob::wasp, Mob::shell};
    const Petal visuals[]{Petal::peas, Petal::missile, Petal::pearl};
    const std::uint8_t native_types[]{6, 7, 8};
    const double radii[]{10.5, 16.5, 16.5};
    for (std::size_t index = 0; index < std::size(kinds); ++index) {
      const auto source = spawn_mob_from_catalog(kinds[index], Rarity::rare,
          spawn + core::Vec2{-220.0 + 220.0 * index, -170});
      profiles_.at(source).damage = 0;
      profiles_.at(source).status.shock_until = elapsed_ + 60;
      const auto effect = spawn_effect_petal(visuals[index], Rarity::rare,
          "Recorded Ocean/Jungle projectile", spawn + core::Vec2{-220.0 + 220.0 * index, 100},
          radii[index], {}, 60, {}, {});
      auto& value = profiles_.at(effect);
      value.native_projectile_type = native_types[index];
      value.projectile_source = source;
      value.hostile = false;
      // Wasp's normal initializer supplies its fourth, mounted native type7.
    }
    const auto head = spawn_mob_from_catalog(Mob::leech, Rarity::common,
                                             spawn + core::Vec2{120, 230});
    for (auto& [entity, value] : profiles_) {
      if (entity != head && value.health_owner != head) continue;
      value.damage = 0;
      value.status.shock_until = elapsed_ + 60;
    }
  } else if (name == "recorded-native") {
    // A development scene for the frozen client's recorded native effects.
    // Combat emits the Lightning coordinates and Shell grants its real shield.
    const Mob kinds[]{Mob::dandelion, Mob::hornet, Mob::bumble_bee, Mob::spider};
    const core::Vec2 offsets[]{{-180, -110}, {0, -170}, {180, -110}, {210, 130}};
    core::EntityId sources[4];
    for (std::size_t index = 0; index < std::size(kinds); ++index) {
      sources[index] = spawn_mob_from_catalog(kinds[index], Rarity::rare, spawn + offsets[index]);
      auto& source = profiles_.at(sources[index]);
      source.damage = 0;
      source.status.shock_until = elapsed_ + 30;
    }
    const Petal visuals[]{Petal::dandelion, Petal::missile, Petal::pollen};
    const std::uint8_t native_types[]{1, 2, 5};
    const double radii[]{16.2, 16.5, 10.5};
    for (std::size_t index = 0; index < std::size(visuals); ++index) {
      const auto effect = spawn_effect_petal(
          visuals[index], Rarity::rare, "Recorded native visual",
          spawn + core::Vec2{-180.0 + 120.0 * index, 110}, radii[index], {}, 30, {}, {});
      auto& value = profiles_.at(effect);
      value.native_projectile_type = native_types[index];
      value.projectile_source = sources[index];
      value.hostile = false;  // Stationary display fixture; retain the native source link.
    }
    const auto web = spawn_ground_petal(Petal::web, Rarity::rare,
                                        spawn + core::Vec2{210, 40}, 17.85, 30, 0);
    profiles_.at(web).native_web = true;
    profiles_.at(web).projectile_source = sources[3];
    for (const auto& [account, player] : players_.records()) {
      if (player.phase != sim::PlayerPhase::alive) continue;
      const auto position = store_.find(player.body)->position;
      spawn_ground_petal(Petal::electric_web, Rarity::rare,
                         spawn + core::Vec2{-210, 40}, 70, 30, 0, player.life);
      spawn_petal_from_catalog(player.life, Petal::shell, Rarity::rare, position, 58, 0);
      petal_slots_.back().active_seconds = petal_slots_.back().activation_seconds;
      const auto origin = spawn + core::Vec2{-210, -80};
      const auto lightning = spawn_effect_petal(Petal::lightning, Rarity::rare,
          "Lightning source", origin, 5, {}, 1, player.life, account);
      spawn_lightning(lightning, account, player.life, origin, 1, 3, 230, 0.4);
      erase_entity(lightning);
      break;
    }
  } else if (name == "target") {
    const auto target = spawn_mob(Mob::rock, spawn + core::Vec2{150, 0}, 30, 20);
    profiles_.at(target).damage = 10;
  } else if (name == "orbit") {
    // A durable target inside the expanded attack orbit but outside body
    // contact, so a test can observe petal narrow-phase contact repeatedly
    // without a Missile killing the target first. Development-only.
    const auto target = spawn_mob(Mob::rock, spawn + core::Vec2{120, 0}, 30, 500);
    profiles_.at(target).damage = 0;
  } else if (name == "death" || name == "wall") {
    for (const auto& [account, player] : players_.records()) {
      (void)account;
      const auto* body = store_.find(player.body);
      if (body && player.phase == sim::PlayerPhase::alive) {
        const auto target = spawn_mob(
            Mob::rock, body->position + (name == "wall" ? core::Vec2{0, 45} : core::Vec2{45, 0}),
            35, 10000);
        profiles_.at(target).damage = name == "death" ? 200 : 10;
      }
    }
  } else if (name == "drop") {
    const auto reachable = map_->resolve_move(spawn, {300, 0}, player_radius);
    spawn_drop(Petal::basic, Rarity::unusual, reachable);
  }
  record("fixture", {}, {}, spawn, 0, std::string(name));
}
void WorldInstance::record(std::string type, core::EntityId entity, core::LifeId life,
                           core::Vec2 position, double value, std::string cause,
                           core::EntityId attacker, core::AccountId owner,
                           core::LifeId attacker_life, double hit_damage) {
  if (event_sequence_ == std::numeric_limits<std::uint64_t>::max()) {
    throw std::overflow_error("World event sequence exhausted");
  }
  const auto* entity_profile = profile(entity);
  events_.push_back({tick_, std::move(type), entity, life, position, value, ++event_sequence_,
                     std::move(cause), attacker, owner, attacker_life,
                     entity_profile ? entity_profile->health : 0, {}, hit_damage});
  if (events_.size() > maximum_event_log) {
    events_.pop_front();
  }
}
std::deque<WorldEvent>::const_iterator WorldInstance::events_after(std::uint64_t cursor) const {
  return std::ranges::upper_bound(events_, cursor, {}, &WorldEvent::sequence);
}

std::string WorldInstance::digest() const {
  std::ostringstream out;
  out << std::setprecision(17);
  out << "world.instance-digest/3\n";
  out << "id " << id_.value() << "\ntick " << tick_ << "\ntime " << elapsed_ << '\n';
  out << "epoch " << drop_epoch_ << '\n';
  for (const auto& [account, player] : players_.records()) {
    out << "player " << account.value() << ' ' << player.controller.value() << ' '
        << player.life.value() << ' ' << static_cast<unsigned>(player.phase) << ' '
        << player.lifeEpoch << ' ' << player.lastInputSequence << ' ' << player.attack << ' '
        << player.defend << ' ' << player.aimAngle << ' ' << player.aimDistance << '\n';
  }
  for (const auto& body : store_.snapshot()) {
    const auto* value = profile(body.id);
    out << "body " << body.id.slot << ' ' << body.id.generation << ' ' << body.life.value() << ' '
        << (value ? entity_kind_name(value->kind) : "?") << ' ' << body.position.x << ' '
        << body.position.y << ' ' << body.alive << ' ' << (value ? value->health : 0) << ' '
        << (value ? value->orbit_phase : 0) << '\n';
    if (value) {
      out << "profile " << value->owner.value() << ' ' << value->owner_life.value() << ' '
          << client_entity_type(value->kind, value->petal, value->mob, value->map_object) << ' '
          << client_rarity(value->rarity) << ' ' << value->radius << ' ' << value->display_radius
          << ' ' << value->max_health << ' ' << value->damage << ' ' << value->speed << ' '
          << value->aggro_radius << ' ' << value->velocity.x << ' ' << value->velocity.y << ' '
          << value->lifetime << ' ' << value->next_action_time << ' '
          << value->status.invulnerable_until << ' ' << value->knockback.x << ' '
          << value->knockback.y << '\n';
    }
  }
  for (const auto& slot : petal_slots_) {
    out << "petal " << slot.owner_life.value() << ' ' << slot.entity.slot << ' '
        << slot.entity.generation << ' ' << client_petal(slot.kind) << ' '
        << client_rarity(slot.rarity) << ' ' << slot.phase << ' ' << slot.reload_remaining << ' '
        << slot.active_seconds << '\n';
  }
  for (const auto& drop : drops_) {
    out << "drop " << drop.key << ' ' << client_petal(drop.kind) << ' '
        << client_rarity(drop.rarity) << ' ' << drop.count << '\n';
  }
  for (const auto& [entity, contribution] : contributions_) {
    for (const auto& [account, amount] : contribution) {
      out << "contribution " << entity.slot << ' ' << entity.generation << ' ' << account.value()
          << ' ' << amount << '\n';
    }
  }
  out << "event " << event_sequence_ << "\ndrop " << drop_sequence_ << '\n';
  out << "rng " << rng_.seed() << ' ' << rng_.draws(core::RngStream::ecology) << ' '
      << rng_.draws(core::RngStream::effects) << '\n';
  for (const auto& slot : spawn_slots_) {
    out << "spawn " << slot.population << ' ' << slot.next_spawn << '\n';
  }
  return out.str();
}

}  // namespace florr::world
