#include "app/session.hpp"

#include <fstream>
#include "app/world_router.hpp"
#include "core/hash.hpp"
#include "wire/combat_projection.hpp"
#include "wire/identity.hpp"
#include "wire/passkey.hpp"
#include "wire/player_settings.hpp"
#include "wire/protocol.hpp"
#include "wire/projection.hpp"
#include "wire/reader.hpp"
#include "wire/requests.hpp"
#include "world/level_stats.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <iterator>
#include <limits>
#include <numbers>
#include <random>
#include <set>
#include <sstream>
#include <utility>

namespace florr::app {

namespace content = world;
namespace client_command = wire::protocol::client_command;
namespace server_command = wire::protocol::server_command;
namespace transport = wire::protocol::transport;
namespace {
// f482's native main-map table; this selector is distinct from resource kind.
constexpr std::array<std::string_view, 5> main_maps{"garden", "desert", "ocean", "jungle", "hel"};

// Every admission to the shared world receives this many random Super petals.
constexpr std::uint32_t join_super_petals = 20;

// Durable operation IDs remain stable across randomized client wire IDs.
std::uint32_t equipment_operation(std::uint32_t command) {
  switch (command) {
    case client_command::swap_equipment:
      return store::equipment_operation::swap;
    case client_command::select_loadout:
      return store::equipment_operation::select_loadout;
    case client_command::equip_from_inventory:
      return store::equipment_operation::equip_from_inventory;
    case client_command::assign_secondary:
      return store::equipment_operation::assign_secondary;
    case client_command::unequip_to_inventory:
      return store::equipment_operation::unequip_to_inventory;
    default:
      throw std::logic_error("Unexpected equipment request");
  }
}

bool selectable_main_map(const WorldRouter* router, const world::WorldInstance* world,
                         std::string_view map) {
  return router ? router->maps().contains(std::string(map)) || router->find_world(map)
                : world && world->map().map_id() == map;
}
core::AccountId account_from_token(std::string_view token) {
  // Visitor tokens are opaque credentials; the account identity is a stable
  // non-reversible projection so the world never stores the credential itself.
  const auto digest = core::sha256_hex(token);
  std::uint64_t value{};
  for (std::size_t i = 0; i < 16; ++i) {
    const char digit = digest[i];
    value =
        (value << 4) | static_cast<std::uint64_t>(digit <= '9' ? digit - '0' : digit - 'a' + 10);
  }
  return core::AccountId(value == 0 ? 1 : value);
}
world::Loadout world_loadout(const wire::Equipment& equipment) {
  world::Loadout result{};
  for (std::size_t i = 0; i < equipment.size(); ++i) {
    if (!equipment[i].type) {
      continue;
    }
    const auto kind = content::petal_from_client(equipment[i].type);
    const auto rarity = content::rarity_from_client(equipment[i].rarity);
    if (!kind || !rarity) {
      throw std::runtime_error("Unknown equipped item");
    }
    result[i] = {*kind, *rarity};
  }
  return result;
}
wire::Equipment projected_equipment(const LogicalSession& state,
                                    const world::WorldEntityView& entity) {
  if (entity.owner == state.account) {
    return state.equipment;
  }
  wire::Equipment result{};
  if (const auto* saved = state.world->loadout(entity.owner)) {
    for (std::size_t i = 0; i < result.size(); ++i) {
      result[i] = {content::client_petal((*saved)[i].kind),
                   static_cast<std::uint8_t>(content::client_rarity((*saved)[i].rarity))};
    }
  } else {
    std::size_t index{};
    for (const auto& petal : state.world->petal_states()) {
      if (petal.owner_life != entity.life || index == 10) {
        continue;
      }
      result[index++] = {content::client_petal(petal.kind), 0};
    }
  }
  return result;
}
wire::TalentBits projected_talents(const LogicalSession& state,
                                    const world::WorldEntityView& entity) {
  wire::TalentBits result{};
  for (const auto id : state.world->player_talents(entity.owner)) {
    result.at(id / 8) |= static_cast<std::uint8_t>(1u << (id % 8));
  }
  return result;
}
std::optional<wire::TalentStatusLabel> projected_second_chance(
    const world::WorldEntityView& entity) {
  return wire::second_chance_status_label(entity.second_chance_active_remaining,
      entity.second_chance_active_duration, entity.second_chance_cooldown_remaining,
      entity.second_chance_cooldown_duration);
}
std::string name_feedback(const std::string& error) {
  if (error == "name-taken") {
    return "Nickname already taken.";
  }
  if (error == "name-permanent") {
    return "This name is permanent and cannot be changed later.";
  }
  if (error == "invalid-name") {
    return "Your name must be alphanumeric or _-, and contain 3~13 chars.";
  }
  return "Internal error, try again later.";
}
std::uint16_t wire_angle(const world::WorldEntityView& entity) {
  // Player flowers stay upright; facing still drives authoritative movement
  // and aimed petals/projectiles, whose own transforms retain their rotation.
  if (entity.kind == world::EntityKind::player) {
    return 0;
  }
  const double angle = std::atan2(entity.facing.y, entity.facing.x);
  const double turns = angle / (2.0 * 3.14159265358979323846);
  const double normalized = turns - std::floor(turns);
  return static_cast<std::uint16_t>(std::min(65535.0, std::floor(normalized * 65536.0)));
}
wire::GuestProfile stored_profile(store::Guests& guests, const LogicalSession& state,
                                  const WorldRouter* router) {
  wire::GuestProfile result;
  // f1969 uses this public account ID as the resident credential's user.id.
  // Keep the secret guest/session bearer in command identity only.
  result.token = core::sha256_hex("passkey-user/1:" + state.identity);
  result.nickname = state.name;
  result.has_passkey = guests.has_passkey(state.identity);
  result.experience = guests.experience(state.identity);
  for (const auto id : guests.talents(state.identity)) {
    result.talents.at(id / 8) |= static_cast<std::uint8_t>(1u << (id % 8));
  }
  for (const auto& entry : guests.inventory(state.identity)) {
    if (entry.count < 0 ||
        static_cast<std::uint64_t>(entry.count) > std::numeric_limits<std::uint32_t>::max()) {
      throw std::runtime_error("Inventory count exceeds the current client profile limit");
    }
    result.inventory[wire::inventory_slot_index(entry.type, entry.rarity)] =
        static_cast<std::uint32_t>(entry.count);
  }
  for (const auto& entry : guests.mob_defeats(state.identity)) {
    constexpr auto rarities = wire::GuestProfile::gallery_rarities;
    if (entry.type < wire::GuestProfile::gallery_species && entry.rarity < rarities) {
      result.mob_defeats[entry.type * rarities + entry.rarity] = entry.count;
    }
  }
  for (const auto& map : guests.visited_maps(state.identity)) {
    if (!selectable_main_map(router, state.world, map)) continue;
    for (std::size_t index = 0; index < main_maps.size(); ++index) {
      if (map == main_maps[index]) result.visited_main_maps |= std::uint16_t(1u << index);
    }
  }
  return result;
}
wire::PlayerSettings stored_settings(store::Guests& guests, const LogicalSession& state) {
  const auto saved = guests.settings(state.identity);
  wire::PlayerSettings result;
  result.auto_save = saved.auto_save;
  for (const auto& preset : saved.loadouts) {
    wire::SavedLoadout loadout;
    loadout.index = preset.index;
    loadout.zoom = preset.zoom;
    for (const auto& item : preset.equipment) {
      loadout.equipment.at(item.slot) = {item.type, static_cast<std::uint8_t>(item.rarity)};
    }
    result.loadouts.push_back(loadout);
  }
  return result;
}
constexpr std::uint32_t region_handle = 32771;
constexpr std::uint32_t view_handle = 32770;
constexpr std::uint8_t flower_layer = 16;
constexpr std::uint8_t petal_layer = 15;
std::uint8_t mob_render_layer(world::Mob kind) {
  switch (kind) {
    case world::Mob::ant_hole: return 4;
    case world::Mob::garbage:
    case world::Mob::rock:
    case world::Mob::dandelion: return 9;
    default: return 12;
  }
}
// Field 89 bit 2 is the original client's start-page gate: with this bit set
// and no local player entity the title screen reaches status 0 and draws the
// Ready button. Clearing it enters the world. This is an observed consumer
// state, not a value the host writes into browser memory.
constexpr std::uint8_t ready_view_flags = 4;

Bytes world_clock_record() {
  return wire::world_time_delta(
      region_handle, std::chrono::duration<double, std::milli>(
          std::chrono::steady_clock::now().time_since_epoch()).count(),
      std::floor(std::chrono::duration<double>(
          std::chrono::system_clock::now().time_since_epoch()).count()));
}

void append_transfer_motion(LogicalSession& state, double seconds, std::vector<Bytes>& records) {
  const auto rotate = [](core::Vec2 value, double angle) {
    const auto c = std::cos(angle), s = std::sin(angle);
    return core::Vec2{value.x * c - value.y * s, value.x * s + value.y * c};
  };
  auto position = state.transfer_source_position;
  if (state.transfer_source_portal && seconds > 0) {
    // Recording ticks41671337..43 settle near radius48 and -10.6 rad/s.
    // Preserve the entry point and ease its radius into that measured orbit.
    // This is a presentation trajectory, not a second authoritative body.
    const auto offset = position - *state.transfer_source_portal;
    const auto radius = 47.5 + (offset.length() - 47.5) * std::exp(-10 * seconds);
    position = *state.transfer_source_portal +
        rotate(core::normalized_or(offset, {1, 0}, 0), -10.6 * seconds) * radius;
  }
  records.push_back(wire::position_delta(
      {state.transfer_source_handle, static_cast<float>(position.x),
       static_cast<float>(position.y), static_cast<float>(state.transfer_source_radius), 0, "", 0}));
  for (const auto& petal : state.transfer_source_petals) {
    const auto angle = state.transfer_petal_speed * seconds;
    const auto point = position + rotate(petal.offset, angle);
    const auto turns = static_cast<double>(petal.angle) / 65536 + angle / (2 * std::numbers::pi);
    const auto facing = static_cast<std::uint16_t>(
        std::floor((turns - std::floor(turns)) * 65536));
    records.push_back(wire::position_delta(
        {petal.handle, static_cast<float>(point.x), static_cast<float>(point.y),
         static_cast<float>(petal.radius), facing, "", 0}));
  }
  state.entity_x = static_cast<float>(position.x);
  state.entity_y = static_cast<float>(position.y);
  records.push_back(wire::camera_delta(view_handle, state.entity_x, state.entity_y));
}

std::vector<Bytes> spawned_world_records(const LogicalSession& state) {
  const wire::BasicEntity entity{state.entity_handle,
                                 state.entity_x,
                                 state.entity_y,
                                 25,
                                 0,
                                 state.name.empty() ? "Local guest" : state.name,
                                 0};
  return {
      wire::full_transform_entity(entity, region_handle),
      wire::basic_appearance_delta(entity),
      wire::camera_delta(view_handle, state.entity_x, state.entity_y),
      wire::view_delta(view_handle, state.entity_handle, 0),
  };
}
std::vector<Bytes> start_page_records(const LogicalSession& state) {
  return {
      wire::full_transform_entity({region_handle, 0, 0, 25, 0, "", 0}),
      wire::map_region_delta(
          region_handle, state.world ? wire::map_resource_kind(state.world->map().map_id()) : 1),
      world_clock_record(),
      wire::camera_delta(view_handle, state.entity_x, state.entity_y),
      wire::view_delta(view_handle, 0, ready_view_flags),
  };
}
std::vector<Bytes> current_world_records(const LogicalSession& state) {
  // The start page owns the region and view but no player: the original
  // client's Ready button is drawn from that state, and its click is request
  // 25. A spawned session keeps the full player projection below.
  if (!state.playing) {
    return start_page_records(state);
  }
  const std::vector<Bytes> region{
      wire::full_transform_entity({region_handle, 0, 0, 25, 0, "", 0}),
      wire::map_region_delta(
          region_handle, state.world ? wire::map_resource_kind(state.world->map().map_id()) : 1),
      world_clock_record(),
  };
  if (state.projection_phase == static_cast<std::uint8_t>(ProjectionStep::deleted)) {
    // A spawned session whose fixture deleted its player still keeps the
    // in-game view gate; it must not fall back to the start page.
    auto records = region;
    records.push_back(wire::camera_delta(view_handle, state.entity_x, state.entity_y));
    records.push_back(wire::view_delta(view_handle, 0, 0));
    return records;
  }
  auto records = region;
  const auto spawned = spawned_world_records(state);
  records.insert(records.end(), spawned.begin(), spawned.end());
  return records;
}
std::vector<Bytes> world_region_records(const LogicalSession& state) {
  return {
      wire::full_transform_entity({region_handle, 0, 0, 25, 0, "", 0}),
      wire::map_region_delta(region_handle, wire::map_resource_kind(state.world->map().map_id())),
      world_clock_record(),
  };
}
std::uint32_t allocate_wire_handle(LogicalSession& state) {
  std::uint32_t handle;
  if (!state.reusable_handles.empty()) {
    handle = state.reusable_handles.back();
    state.reusable_handles.pop_back();
  } else {
    if (state.next_handle > 65535) {
      throw std::runtime_error("Projection entity slots exhausted");
    }
    handle = state.next_handle++;
  }
  state.allocated_handles.insert(handle);
  return handle;
}
void recycle_wire_handles(LogicalSession& state, std::span<const std::uint32_t> deleted) {
  for (const auto handle : deleted) {
    // Only dynamically allocated slots belong to this pool. A repeated or old
    // generation deletion must never release the current occupant twice.
    if (!state.allocated_handles.erase(handle)) continue;
    if (handle <= std::numeric_limits<std::uint32_t>::max() - 32768) {
      state.reusable_handles.push_back(handle + 32768);
    }
  }
}
void append_map_portals(LogicalSession& state, std::vector<Bytes>& records) {
  if (!state.portal_handles.empty()) {
    return;
  }
  for (const auto& warp : state.world->map().warps()) {
    if (warp.kind != "warp" || warp.map.empty()) {
      continue;
    }
    try {
      (void)wire::map_resource_kind(warp.map);
    } catch (const std::invalid_argument&) {
      continue;  // Only the enabled static destinations have a working route.
    }
    const auto handle = allocate_wire_handle(state);
    state.portal_handles.push_back(handle);
    // Recording seq331: radius100, layer7, white, parent=map region.
    records.push_back(
        wire::full_transform_entity({handle, static_cast<float>(warp.position.x),
                                     static_cast<float>(warp.position.y), 100, 0, "", 0},
                                    region_handle));
    records.push_back(wire::entity_style_delta(handle, "", 7));
    records.push_back(wire::portal_appearance_delta(handle));
  }
}
std::uint32_t handle_for(LogicalSession& state, core::EntityId id) {
  if (id == state.body) {
    state.wire_handles[id] = state.entity_handle;
    return state.entity_handle;
  }
  const auto found = state.wire_handles.find(id);
  if (found != state.wire_handles.end()) {
    return found->second;
  }
  const auto handle = allocate_wire_handle(state);
  state.wire_handles.emplace(id, handle);
  return handle;
}
void append_petal_slots(LogicalSession& state, std::vector<Bytes>& records) {
  constexpr auto full_health = std::numeric_limits<std::uint8_t>::max();
  constexpr auto ready = std::numeric_limits<std::uint16_t>::max();
  const auto slots = state.world->petal_slot_status(state.life);
  const auto count = state.world->talent_stats(state.account).slots;
  for (std::size_t slot = 0; slot < std::min(count, slots.size()); ++slot) {
    // Recorded exhausted charge petals send zero alongside their recharge.
    // Preserve a positive byte for a living petal whose tiny HP rounds to zero:
    // the original renderer treats a zero health byte as the default full mask.
    const auto health = slots[slot].health_fraction <= 0 ? std::uint8_t{0}
        : static_cast<std::uint8_t>(
              std::clamp(std::lround(slots[slot].health_fraction * full_health), 1L, 255L));
    const auto recharge =
        static_cast<std::uint16_t>(std::clamp(slots[slot].recharge_progress, 0.0, 1.0) * ready);
    const auto counter = slots[slot].counter;
    auto& previous = state.petal_slots[slot];
    const auto disabled = slots[slot].disabled;
    if (!previous.handle && health == full_health && recharge == ready && !counter && !disabled) {
      continue;
    }
    if (!previous.handle || previous.health != health || previous.recharge != recharge ||
        previous.disabled != disabled) {
      if (!previous.handle) {
        previous.handle = allocate_wire_handle(state);
      }
      records.push_back(wire::petal_slot_delta(previous.handle, static_cast<std::uint8_t>(slot),
                                               health, recharge, disabled));
      previous.health = health;
      previous.recharge = recharge;
      previous.disabled = disabled;
    }
    if (previous.counter != counter) {
      records.push_back(wire::petal_slot_counter_delta(previous.handle, counter));
      previous.counter = counter;
    }
  }
}
void clear_petal_slots(LogicalSession& state, std::vector<std::uint32_t>& deleted) {
  for (const auto& previous : state.petal_slots) {
    if (previous.handle) {
      deleted.push_back(previous.handle);
    }
  }
  state.petal_slots = {};
}
Bytes death_source_record(const LogicalSession& state) {
  const auto* player = state.world->profile(state.body);
  if (player && player->poison_death) return wire::death_source_delta(view_handle, 0, 0, true);
  if (player && player->killer_mob) {
    const auto [mob, rarity] = *player->killer_mob;
    return wire::death_source_delta(view_handle, content::client_mob(mob),
                                    content::client_rarity(rarity));
  }
  return wire::death_source_delta(view_handle);
}
std::vector<Bytes> world_entity_records(LogicalSession& state, const world::WorldEntityView& entity,
                                        bool appearance = true) {
  const auto handle = handle_for(state, entity.id);
  // Simulation positions are absolute for every kind, including orbiting petals.
  // Attached native Dandelion seeds / Wasp missiles use field44 and local coordinates.
  const auto position = entity.projectile_attached ? entity.projectile_offset : entity.position;
  const auto parent = region_handle;
  const wire::BasicEntity projected{handle,
                                    static_cast<float>(position.x),
                                    static_cast<float>(position.y),
                                    static_cast<float>(entity.radius),
                                    wire_angle(entity),
                                    entity.name,
                                    0};
  const auto arriving = entity.kind == world::EntityKind::drop;
  std::vector<Bytes> records{wire::full_transform_entity(projected, parent, arriving)};
  if (appearance) {
    using Kind = world::EntityKind;
    const auto layer = entity.native_web ? 2
                       : entity.native_projectile_type
                           ? entity.native_projectile_type == 5 ? 11 : 14
                       : entity.kind == Kind::petal ? petal_layer
                       : entity.kind == Kind::mob   ? mob_render_layer(entity.mob)
                       : entity.kind == Kind::drop  ? 10
                       : entity.kind == Kind::projectile ? 14
                                                         : 0;
    records.push_back(entity.kind == Kind::player
                          ? wire::basic_appearance_delta(projected, entity.alive ? flower_layer : 6)
                          : wire::entity_style_delta(handle, entity.name,
                                                     static_cast<std::uint8_t>(layer)));
    if (entity.native_web || entity.native_projectile_type) {
      const auto source = state.wire_handles.find(entity.projectile_source);
      const auto source_handle = source == state.wire_handles.end() ? 0 : source->second;
      records.push_back(entity.native_web
                            ? wire::mob_web_appearance_delta(
                                  handle, source_handle,
                                  entity.petal == world::Petal::electric_web
                                      ? 3 : entity.owner_life.valid() ? 1 : 0)
                            : wire::mob_projectile_appearance_delta(
                                  handle, entity.native_projectile_type, source_handle,
                                  entity.projectile_attached));
      if (entity.native_web) records.push_back(wire::entity_render_flags_delta(handle, 8));
    } else if (entity.kind == Kind::petal || entity.kind == Kind::projectile) {
      records.push_back(wire::petal_appearance_delta(handle, content::client_petal(entity.petal),
                                                     content::client_rarity(entity.rarity)));
      if (entity.kind == Kind::petal) {
        const auto* owner = state.world->players().find_life(entity.owner_life);
        const auto flower = owner ? state.wire_handles.find(owner->body) : state.wire_handles.end();
        if (flower != state.wire_handles.end())
          records.push_back(wire::petal_owner_delta(handle, flower->second));
      }
    } else if (entity.kind == Kind::mob) {
      const auto type = entity.map_object != world::MapObjectKind::none
                            ? world::client_map_object(entity.map_object)
                            : content::client_mob(entity.mob);
      records.push_back(
          wire::mob_appearance_delta(handle, type, content::client_rarity(entity.rarity),
                                    entity.owner.valid() ? 1 : 0));
      if (entity.mob != world::Mob::leech_body && entity.mob_state)
        records.push_back(wire::mob_state_delta(handle, entity.mob_state));
      if (entity.projectile_attached) {
        const auto carrier = state.wire_handles.find(entity.projectile_source);
        records.push_back(wire::entity_attachment_delta(
            handle, carrier == state.wire_handles.end() ? 0 : carrier->second));
      }
      if (entity.segmented) {
        const auto leader = state.wire_handles.find(entity.segment_leader);
        records.push_back(wire::segment_leader_delta(
            handle, leader == state.wire_handles.end() ? 0 : leader->second));
      }
    } else if (entity.kind == Kind::drop) {
      records.push_back(wire::drop_appearance_delta(handle, content::client_petal(entity.petal),
                                                    content::client_rarity(entity.rarity)));
      records.push_back(wire::drop_state_delta(handle, false));
    }
    records.push_back(wire::health_delta(handle, entity.health, entity.max_health,
                                         entity.kind == Kind::player ? (entity.alive ? 3 : 2)
                                         : entity.kind == Kind::mob ? 2 : 0, entity.shield));
    if (entity.effect_flags)
      records.push_back(wire::entity_effect_flags_delta(handle, entity.effect_flags));
    if (entity.id == state.body && !entity.alive) {
      records.push_back(death_source_record(state));
    }
    if (entity.kind == Kind::player) {
      if (const auto status = projected_second_chance(entity))
        records.push_back(wire::talent_status_delta(handle, 1, status));
      records.push_back(wire::player_face_delta(handle, entity.attack, entity.defend, entity.facing,
                                                entity.appearance_flags));
      const auto talents = projected_talents(state, entity);
      records.push_back(wire::player_talents_delta(handle, talents));
      state.last_talents[entity.id] = talents;
      const auto equipment = projected_equipment(state, entity);
      records.push_back(wire::equipment_delta(handle, equipment));
      state.last_equipment[entity.id] = equipment;
    }
  }
  state.last_entities[entity.id] = entity;
  return records;
}
double world_interest_radius(const LogicalSession& state) {
  // Field 90 zooms the native camera out as vision grows. Use the same
  // authoritative scale for selection so Antennae never reveal an empty ring.
  return 4096 * (1 + state.world->player_stats(state.life).vision_delta);
}
std::vector<Bytes> world_baseline_records(LogicalSession& state, bool include_region = false) {
  std::vector<Bytes> records;
  if (include_region) {
    records = world_region_records(state);
  }
  const auto* world = state.world;
  const auto* player = world->players().find_life(state.life);
  if (player == nullptr || !player->body.valid()) {
    return records;
  }
  append_map_portals(state, records);
  const auto* player_body = player->body.valid() ? world->bodies().find(player->body) : nullptr;
  const auto center = player_body != nullptr ? player_body->position : world->spawn_point();
  auto entities = world->entities_in_interest(center, world_interest_radius(state));
  // Personal loot: another player's drop is not part of this view.
  std::erase_if(entities, [&](const auto& candidate) {
    return candidate.kind == world::EntityKind::drop && candidate.owner_life.valid() &&
           candidate.owner_life != state.life;
  });
  // Allocate only entities actually selected for this view, before resolving
  // owner/source links. Reused lower slots can precede their spawning mob.
  for (const auto& entity : entities) (void)handle_for(state, entity.id);
  for (const auto& entity : entities) {
    auto entity_records = world_entity_records(state, entity);
    records.insert(records.end(), entity_records.begin(), entity_records.end());
  }
  append_petal_slots(state, records);
  if (const auto* body = world->bodies().find(player->body)) {
    state.entity_x = static_cast<float>(body->position.x);
    state.entity_y = static_cast<float>(body->position.y);
    records.push_back(wire::camera_delta(32770, state.entity_x, state.entity_y));
    state.view_zoom = static_cast<float>(1 / (1 + world->player_stats(state.life).vision_delta));
    records.push_back(wire::view_delta(32770, state.entity_handle, 0, state.view_zoom));
    state.follow_pending = false;
    state.world_baseline = true;
  }
  return records;
}
std::vector<Bytes> world_delta_records(LogicalSession& state) {
  const auto* world = state.world;
  std::vector<Bytes> records;
  std::vector<std::uint32_t> deleted;
  const auto* player = world->players().find_life(state.life);
  const auto* player_body =
      player != nullptr && player->body.valid() ? world->bodies().find(player->body) : nullptr;
  const auto player_position =
      player_body != nullptr ? player_body->position : world->spawn_point();
  auto entities = world->entities_in_interest(player_position, world_interest_radius(state));
  // Personal loot: never project a drop that belongs to another player's life.
  std::erase_if(entities, [&](const auto& candidate) {
    return candidate.kind == world::EntityKind::drop && candidate.owner_life.valid() &&
           candidate.owner_life != state.life;
  });
  // Allocate handles for the entire view before emitting references between
  // entities. The interest query supplies unique entities in identity order.
  struct Projection {
    std::uint32_t handle;
    world::WorldEntityView* last;
  };
  std::vector<Projection> projections;
  projections.reserve(entities.size());
  std::vector<core::EntityId> newly_visible;
  for (const auto& entity : entities) {
    const auto last = state.last_entities.find(entity.id);
    if (last == state.last_entities.end()) {
      newly_visible.push_back(entity.id);
    }
    projections.push_back({handle_for(state, entity.id),
                           last == state.last_entities.end() ? nullptr : &last->second});
  }
  const auto entered_view = [&](core::EntityId id) {
    return std::binary_search(newly_visible.begin(), newly_visible.end(), id);
  };
  for (std::size_t i = 0; i < entities.size(); ++i) {
    const auto& entity = entities[i];
    const auto [handle, last] = projections[i];
    if (!last) {
      auto added = world_entity_records(state, entity);
      records.insert(records.end(), std::make_move_iterator(added.begin()),
                     std::make_move_iterator(added.end()));
      continue;
    }
    if (entity.kind == world::EntityKind::player) {
      const auto talents = projected_talents(state, entity);
      if (const auto prior = state.last_talents.find(entity.id);
          prior == state.last_talents.end() || prior->second != talents) {
        records.push_back(wire::player_talents_delta(handle, talents));
        state.last_talents[entity.id] = talents;
      }
      const auto equipment = projected_equipment(state, entity);
      if (const auto prior = state.last_equipment.find(entity.id);
          prior == state.last_equipment.end() || prior->second != equipment) {
        records.push_back(wire::equipment_delta(handle, equipment));
        state.last_equipment[entity.id] = equipment;
      }
    }
    if (entity.segmented &&
        (last->segment_leader != entity.segment_leader || entered_view(entity.segment_leader))) {
      const auto leader = state.wire_handles.find(entity.segment_leader);
      records.push_back(wire::segment_leader_delta(
          handle, leader == state.wire_handles.end() ? 0 : leader->second));
    }
    if ((entity.native_web || entity.native_projectile_type) &&
        (entered_view(entity.projectile_source) ||
         last->projectile_attached != entity.projectile_attached)) {
      const auto source = state.wire_handles.find(entity.projectile_source);
      const auto source_handle = source == state.wire_handles.end() ? 0 : source->second;
      records.push_back(
          entity.native_web
              ? wire::mob_web_appearance_delta(handle, source_handle,
                                               entity.petal == world::Petal::electric_web ? 3
                                               : entity.owner_life.valid()                ? 1
                                                                                          : 0)
              : wire::mob_projectile_appearance_delta(handle, entity.native_projectile_type,
                                                      source_handle, entity.projectile_attached));
    }
    if (last->effect_flags != entity.effect_flags) {
      records.push_back(wire::entity_effect_flags_delta(handle, entity.effect_flags));
    }
    if (entity.kind == world::EntityKind::player &&
        projected_second_chance(*last) != projected_second_chance(entity)) {
      records.push_back(wire::talent_status_delta(handle, 1, projected_second_chance(entity)));
    }
    if (entity.kind == world::EntityKind::mob && entity.mob != world::Mob::leech_body &&
        last->mob_state != entity.mob_state) {
      records.push_back(wire::mob_state_delta(handle, entity.mob_state));
    }
    if (entity.kind == world::EntityKind::mob &&
        (last->projectile_attached != entity.projectile_attached ||
         last->projectile_source != entity.projectile_source ||
         (entity.projectile_attached && entered_view(entity.projectile_source)))) {
      const auto carrier = state.wire_handles.find(entity.projectile_source);
      records.push_back(wire::entity_attachment_delta(handle,
          entity.projectile_attached && carrier != state.wire_handles.end() ? carrier->second : 0));
    }
    if (entity.kind == world::EntityKind::player && last->alive != entity.alive) {
      records.push_back(wire::entity_layer_delta(handle, entity.alive ? flower_layer : 6));
    }
    if (entity.kind == world::EntityKind::player &&
        (last->attack != entity.attack || last->defend != entity.defend ||
         last->appearance_flags != entity.appearance_flags || !(last->facing == entity.facing))) {
      records.push_back(wire::player_face_delta(handle, entity.attack, entity.defend, entity.facing,
                                                entity.appearance_flags));
    }
    if (last->radius != entity.radius) {
      records.push_back(wire::radius_delta(handle, static_cast<float>(entity.radius)));
    }
    if (last->position != entity.position ||
        last->projectile_attached != entity.projectile_attached ||
        !(last->projectile_offset == entity.projectile_offset) ||
        wire_angle(*last) != wire_angle(entity)) {
      const auto position = entity.projectile_attached ? entity.projectile_offset : entity.position;
      const wire::BasicEntity projected{handle,
                                        static_cast<float>(position.x),
                                        static_cast<float>(position.y),
                                        static_cast<float>(entity.radius),
                                        wire_angle(entity),
                                        entity.name,
                                        0};
      records.push_back(wire::position_delta(projected));
    }
    if (last->health != entity.health || last->max_health != entity.max_health ||
        last->shield != entity.shield || last->invulnerable != entity.invulnerable) {
      records.push_back(wire::health_delta(handle, entity.health, entity.max_health,
                                           entity.kind == world::EntityKind::player
                                               ? (entity.alive ? 3 : 2)
                                           : entity.kind == world::EntityKind::mob ? 2 : 0,
                                           entity.shield));
      if (entity.id == state.body && !entity.alive) {
        records.push_back(death_source_record(state));
      }
    }
    *last = entity;
  }
  // Every selected entity has a handle, so the sorted view and handle map can
  // be walked together even while handles outside the view are retired.
  auto visible = entities.begin();
  for (auto it = state.wire_handles.begin(); it != state.wire_handles.end();) {
    if (visible == entities.end() || visible->id != it->first) {
      const auto cached = state.last_entities.find(it->first);
      auto retiring = state.retiring_entities.find(it->first);
      if (retiring == state.retiring_entities.end() && cached != state.last_entities.end() &&
          cached->second.kind != world::EntityKind::player && !world->view(it->first)) {
        core::EntityId pickup_target;
        for (auto event = world->events_after(state.event_cursor); event != world->events().end();
             ++event) {
          if (event->entity == it->first && event->type == "pickup") {
            pickup_target = event->attacker;
            break;
          }
        }
        retiring = state.retiring_entities
                       .emplace(it->first, LogicalSession::RetiringEntity{world->elapsed() + 0.4,
                                                                          pickup_target})
                       .first;
        // Health rendering has an independent native pass. Clear it in the
        // death update instead of leaving the last living bar during the fade.
        records.push_back(wire::health_delta(it->second, 0, cached->second.max_health));
        if (pickup_target.valid()) {
          const auto target = state.wire_handles.find(pickup_target);
          if (target != state.wire_handles.end()) {
            records.push_back(wire::drop_state_delta(it->second, true));
          } else {
            records.push_back(wire::entity_render_flags_delta(it->second, 1));
          }
        } else {
          records.push_back(wire::entity_render_flags_delta(it->second, 1));
        }
      }
      if (retiring != state.retiring_entities.end() &&
          world->elapsed() < retiring->second.expires) {
        if (retiring->second.pickup_target.valid()) {
          if (const auto target = world->view(retiring->second.pickup_target)) {
            // Recorded collected drops keep receiving coordinates as they fly.
            // Retain the real native transform and let its interpolation move
            // toward the collecting flower while component 17 shrinks the card.
            records.push_back(wire::position_delta(
                {it->second, static_cast<float>(target->position.x),
                 static_cast<float>(target->position.y), 12, 0, "", 0}));
          }
        }
        ++it;
        continue;
      }
      deleted.push_back(it->second);
      state.last_entities.erase(it->first);
      state.last_equipment.erase(it->first);
      state.last_talents.erase(it->first);
      state.retiring_entities.erase(it->first);
      it = state.wire_handles.erase(it);
    } else {
      ++visible;
      ++it;
    }
  }
  if (player != nullptr && player_body != nullptr) {
    append_petal_slots(state, records);
    if (const auto* body = player_body) {
      if (state.entity_x != static_cast<float>(body->position.x) ||
          state.entity_y != static_cast<float>(body->position.y)) {
        state.entity_x = static_cast<float>(body->position.x);
        state.entity_y = static_cast<float>(body->position.y);
        records.push_back(wire::camera_delta(32770, state.entity_x, state.entity_y));
      }
    }
    const auto zoom = static_cast<float>(1 / (1 + world->player_stats(state.life).vision_delta));
    if (state.follow_pending || state.view_zoom != zoom) {
      state.view_zoom = zoom;
      records.push_back(wire::view_delta(view_handle, state.entity_handle, 0, zoom));
      state.follow_pending = false;
    }
  }
  if (deleted.empty() && records.empty()) {
    return {};
  }
  // `deleted` is returned through the session projection helper; store it in a
  // thread-local-like field by encoding directly here.
  state.pending_deletions = std::move(deleted);
  return records;
}
std::string random_connection_token() {
  std::random_device entropy;
  std::string token;
  constexpr char hex[] = "0123456789abcdef";
  for (unsigned i = 0; i < 8; ++i) {
    auto value = entropy();
    for (unsigned j = 0; j < 8; ++j) {
      token += hex[value & 15];
      value >>= 4;
    }
  }
  return token;
}
}  // namespace
void Sessions::prune() {
  const auto oldest = std::chrono::steady_clock::now() - std::chrono::minutes(5);
  std::erase_if(sessions_, [this, oldest](const auto& entry) {
    if (!entry.second->connections.empty() || !(entry.second->last_seen < oldest)) {
      return false;
    }
    if (entry.second->world != nullptr && entry.second->account.valid() && current(entry.second)) {
      entry.second->world->enqueue_expire(entry.second->account);
    }
    return true;
  });
}
void Sessions::bind_identity(LogicalSession& state, const std::string& identity) {
  state.identity = identity;
  state.name = guests_.name(identity);
  state.account = account_from_token(identity);
  state.equipment = {};
  for (const auto& item : guests_.equipment(identity)) {
    if (item.slot < state.equipment.size()) {
      state.equipment[item.slot] = {static_cast<std::uint32_t>(item.type),
                                    static_cast<std::uint8_t>(item.rarity)};
    }
  }
  const auto saved_world = guests_.world_progress(identity);
  if (router_ && saved_world) {
    router_->restore_map(state.account, saved_world->map_id);
  }
  state.world = router_ ? router_->world_for(state.account) : world_;
  state.world_progress_pending =
      router_ && state.world &&
      (!saved_world || saved_world->map_id != state.world->map().map_id());
  if (state.world) {
    state.world->enqueue_talents(state.account, guests_.talents(identity));
    state.world->enqueue_level(state.account,
                               world::level_from_experience(guests_.experience(identity)));
    const auto spawn = state.world->map().spawn_point();
    state.entity_x = static_cast<float>(spawn.x);
    state.entity_y = static_cast<float>(spawn.y);
  }
  if (state.world && saved_world && !saved_world->checkpoint_id.empty()) {
    state.world->restore_checkpoint(
        state.account,
        world::CheckpointProgress{saved_world->checkpoint_map, saved_world->checkpoint_id,
                                  saved_world->tier, saved_world->last_touched,
                                  saved_world->death_count, saved_world->eligible});
  }

  if (state.world && !state.name.empty()) {
    state.world->enqueue_name(state.account, state.name);
  }
  if (state.world && state.world->catalog()) {
    state.world->enqueue_loadout(state.account, world_loadout(state.equipment));
  }
}
std::shared_ptr<LogicalSession> Sessions::create(const std::string& account_token) {
  prune();
  if (sessions_.size() >= 1024) {
    throw std::runtime_error("Local session capacity reached");
  }
  const auto identity = guests_.identify(account_token).token;
  // One shared world, no per-player save: every admission resets progression and
  // hands out twenty random Super petals, so everybody enters the same map fresh.
  try {
    guests_.grant_supers_once(identity, join_super_petals);
  } catch (const std::exception&) {
    // A busy store keeps the previous profile; the session still opens.
  }
  // A fresh hello is a new document/group with its own ACKs and projection.
  // Only op49 may share a logical group. The newest group owns account control.
  auto state = std::make_shared<LogicalSession>();
  state->group = next_group_++;
  // admin star: names listed in data/local/admins.txt show a ★ suffix
  {
    std::ifstream admins("data/local/admins.txt");
    std::string line;
    while (std::getline(admins, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (!line.empty() && line == state->name) {
        state->name += " \u2605";
        break;
      }
    }
  }
  bind_identity(*state, identity);
  do {
    state->connection_token = random_connection_token();
  } while (sessions_.contains(state->connection_token));
  state->last_seen = std::chrono::steady_clock::now();
  sessions_.emplace(state->connection_token, state);
  by_identity_[identity] = state;
  if (world_) {
    known_accounts_.try_emplace(state->account, identity);
  }
  return state;
}
bool Sessions::current(const std::shared_ptr<LogicalSession>& state) const {
  const auto found = by_identity_.find(state->identity);
  return found != by_identity_.end() && found->second.lock() == state;
}
bool Sessions::commit_checkpoint(core::AccountId account,
                                 const world::CheckpointProgress& progress) {
  const auto identity = known_accounts_.find(account);
  if (identity == known_accounts_.end()) {
    return false;
  }
  auto* current_world = router_ ? router_->world_for(account) : world_;
  if (!current_world) {
    return false;
  }
  try {
    guests_.save_world_progress(identity->second,
                                store::WorldProgress{current_world->map().map_id(), progress.map_id,
                                                     progress.checkpoint_id, progress.tier,
                                                     progress.last_touched, progress.death_count,
                                                     progress.eligible});
    return true;
  } catch (const std::exception&) {
    return false;
  }
}
bool Sessions::commit_pickup(core::AccountId account, const world::DroppedItem& drop) {
  for (const auto& [token, state] : sessions_) {
    (void)token;
    if (state->account != account || !current(state)) {
      continue;
    }
    try {
      if (drop.count == 0 || drop.count > std::numeric_limits<std::uint32_t>::max()) {
        return false;
      }
      const auto type = content::client_petal(drop.kind);
      const auto rarity = static_cast<int>(content::client_rarity(drop.rarity));
      for (const auto& entry : guests_.inventory(state->identity)) {
        if (entry.type == type && entry.rarity == rarity &&
            (drop.count > std::numeric_limits<std::uint32_t>::max() ||
             static_cast<std::uint64_t>(entry.count) >
                 std::numeric_limits<std::uint32_t>::max() - drop.count)) {
          return false;
        }
      }
      const auto result = guests_.pickup(state->identity, drop.key, type, rarity,
                                         static_cast<std::int64_t>(drop.count), rules_version_);
      return result.committed;
    } catch (const std::exception&) {
      // A busy/failed transaction leaves the drop available for the next tick.
      return false;
    }
  }
  return false;
}
bool Sessions::commit_mob_defeat(const world::MobDefeat& defeat) {
  const auto identity = known_accounts_.find(defeat.account);
  if (identity == known_accounts_.end()) {
    return true;
  }
  try {
    guests_.record_mob_defeat(identity->second, defeat.key, content::client_mob(defeat.kind),
                              content::client_rarity(defeat.rarity), defeat.experience);
    const auto level = world::level_from_experience(guests_.experience(identity->second));
    for (const auto& [token, state] : sessions_) {
      (void)token;
      if (state->account == defeat.account && state->world && current(state)) {
        state->world->enqueue_level(defeat.account, level);
      }
    }
    return true;
  } catch (const std::exception&) {
    return false;
  }
}
std::shared_ptr<LogicalSession> Sessions::resume(const std::string& connection_token) {
  prune();
  const auto found = sessions_.find(connection_token);
  if (found == sessions_.end()) {
    throw std::runtime_error("Unknown or expired connection token");
  }
  if (!current(found->second)) {
    throw std::runtime_error("Account control was replaced by a newer document");
  }
  if (found->second->connections.size() >= 5) {
    throw std::runtime_error("Too many physical session connections");
  }
  return found->second;
}
void Session::disconnect() {
  if (state_ && connection_) {
    const auto connection = connection_;
    state_->connections.erase(connection_);
    state_->last_seen = std::chrono::steady_clock::now();
    if (auto* world = state_->world; world != nullptr && state_->account.valid()) {
      world->enqueue_leave(core::ConnectionId(connection), sim::LeaveKind::disconnected);
      if (state_->playing && !state_->connections.empty() && sessions_.current(state_)) {
        if (state_->control_connection == connection) {
          state_->control_connection = *state_->connections.begin();
          world->enqueue_join(state_->account, core::ConnectionId(state_->control_connection));
        }
      }
    }
    connection_ = 0;
  }
  closed_ = true;
}
Result Session::unsupported(std::uint64_t code, std::string reason) {
  // Bound the feedback state independently of attacker-chosen command IDs.
  if (state_->unsupported.contains(code)) {
    return {};
  }
  if (state_->unsupported.size() >= 32) {
    throw std::runtime_error("Too many unsupported request types");
  }
  state_->unsupported.insert(code);
  const std::array<wire::ReliableCommand, 1> commands{{
      {++state_->reliable_sequence,
       wire::notice_command("W1 local world: this action is not available yet.")},
  }};
  ++sent_;
  return {{codec_.encode_server(wire::reliable_frame(state_->epoch, commands))},
          false,
          std::move(reason)};
}
void Session::leave_world() {
  if (state_->entity_handle > std::numeric_limits<std::uint32_t>::max() - 32768) {
    throw std::runtime_error("Player wire generation exhausted");
  }
  if (auto* world = state_->world; world != nullptr) {
    world->enqueue_leave(core::ConnectionId(state_->control_connection), sim::LeaveKind::voluntary);
    const auto spawn = world->spawn_point();
    state_->entity_x = static_cast<float>(spawn.x);
    state_->entity_y = static_cast<float>(spawn.y);
  }
  for (const auto& [entity, handle] : state_->wire_handles) {
    (void)entity;
    state_->pending_deletions.push_back(handle);
  }
  clear_petal_slots(*state_, state_->pending_deletions);
  // Also covers the standalone projection fixture, which has no world handles.
  state_->pending_deletions.push_back(state_->entity_handle);
  std::sort(state_->pending_deletions.begin(), state_->pending_deletions.end());
  const auto end = std::unique(state_->pending_deletions.begin(), state_->pending_deletions.end());
  state_->pending_deletions.erase(end, state_->pending_deletions.end());
  state_->entity_handle += 32768;
  state_->wire_handles.clear();
  state_->last_entities.clear();
  state_->last_equipment.clear();
  state_->last_talents.clear();
  state_->retiring_entities.clear();
  state_->life = {};
  state_->body = {};
  state_->pending_input.reset();
  state_->playing = false;
  state_->last_confirmed_tick = 0;
  state_->receipt_floor = state_->world_tick + 1;
  state_->spawn_pending = false;
  state_->follow_pending = false;
  state_->world_baseline = false;
  state_->transfer_animation = LogicalSession::TransferAnimation::none;
  state_->transfer_source_petals.clear();
  state_->fixture_mode = false;
  state_->projection_phase = 0;
  state_->start_page_pending = true;
}
void Session::refresh_equipment() {
  state_->last_equipment.erase(state_->body);
  state_->last_talents.erase(state_->body);
  state_->equipment = {};
  for (const auto& item : sessions_.guests_.equipment(state_->identity)) {
    state_->equipment.at(item.slot) = {item.type, static_cast<std::uint8_t>(item.rarity)};
  }
  if (state_->world && state_->world->catalog()) {
    state_->world->enqueue_loadout(state_->account, world_loadout(state_->equipment));
  }
}
std::string Session::select_start_map(std::uint32_t selector) {
  if (state_->playing) return "map-selection-requires-home";
  if (!sessions_.router_ || selector >= main_maps.size()) return "map-unavailable";
  const std::string map(main_maps[selector]);
  const auto visited = sessions_.guests_.visited_maps(state_->identity);
  if (std::find(visited.begin(), visited.end(), map) == visited.end()) return "map-not-visited";
  if (!selectable_main_map(sessions_.router_, state_->world, map) ||
      !sessions_.router_->select_start_map(state_->account, map)) {
    return "map-unavailable";
  }
  sync_world();
  return {};
}
Result Session::receive(std::span<const std::uint8_t> bytes) {
  if (closed_) {
    return {{}, true, {}};
  }
  ++received_;
  try {
    if (bytes.size() > 65536) {
      throw std::runtime_error("Oversized protocol frame");
    }
    const auto frame = codec_.decode_client(bytes);
    if (!identified_) {
      const bool resuming = frame[0] == transport::resume_hello;
      if (resuming) {
        state_ = sessions_.resume(wire::parse_resume_hello(frame));
      } else {
        const auto hello = wire::parse_guest_hello(frame);
        state_ = sessions_.create(hello.player_id);
        if (!state_->account.valid()) {
          state_->account = account_from_token(state_->identity);
        }
      }
      connection_ = sessions_.next_connection_++;
      state_->connections.insert(connection_);
      state_->last_seen = std::chrono::steady_clock::now();
      sync_world();
      if (state_->account.valid()) {
        // A newly identified physical socket is the current controller. This
        // is the same deterministic newest-connection policy as the world
        // registry; old sockets keep reading but their inputs are rejected.
        state_->control_connection = connection_;
      }
      if (auto* world = state_->world;
          world != nullptr && state_->playing && state_->account.valid()) {
        world->enqueue_join(state_->account, core::ConnectionId(connection_));
      }
      identified_ = true;
      if (resuming) {
        if (!publishes()) {
          // This socket only joins the pool. A positive tick here could arrive
          // before a lower tick baseline on the publisher and make the native
          // reader skip that entire baseline. Tick zero confirms this physical
          // handshake without advancing the group's world stream or caches.
          ++sent_;
          return {{codec_.encode_server(
                      wire::snapshot_frame(state_->epoch, 0, state_->request_ack, {}, {}))},
                  false,
                  {}};
        }
        return resume_world();
      }
      state_->profile_version = sessions_.guests_.profile_version(state_->identity);
      state_->sent_profile_version = state_->profile_version;
      state_->profile_delivery_tick =
          sessions_.guests_.pending_pickups(state_->identity).empty() ? 0 : 1;
      const std::array<wire::ReliableCommand, 4> commands{{
          {1, wire::identity_command(state_->identity)},
          {2, wire::profile_command(stored_profile(sessions_.guests_, *state_, sessions_.router_))},
          {++state_->reliable_sequence,
           wire::Writer{}.varuint(server_command::initialize).varuint(0).bytes},
          {++state_->reliable_sequence,
           wire::player_settings_command(stored_settings(sessions_.guests_, *state_))},
      }};
      auto records = current_world_records(*state_);
      if (auto* world = state_->world;
          world != nullptr && state_->playing && state_->life.valid()) {
        records = world_baseline_records(*state_, true);
      }
      state_->world_tick = 1;
      state_->last_projection_tick = 1;
      state_->publisher_connection = connection_;
      sent_ += 3;
      return {{codec_.encode_server(wire::reliable_frame(state_->epoch, commands)),
               codec_.encode_server(wire::snapshot_frame(state_->epoch, state_->world_tick,
                                                         state_->request_ack, {}, records)),
               codec_.encode_server(wire::connection_token_frame(state_->connection_token))},
              false,
              {}};
    }
    state_->last_seen = std::chrono::steady_clock::now();
    if (!sessions_.current(state_)) {
      // A replaced document keeps its socket open in a read-only state. Closing
      // it here makes the original client's transport recovery immediately
      // reconnect and steal authority back from the newer document, so the
      // newest-wins policy would oscillate under ordinary old-page input.
      ++state_->stale_frames;
      return {};
    }
    switch (frame[0]) {
      case transport::client_reliable: {
        // Check the epoch before parsing the potentially large command body.
        // Other baselines cannot advance this connection's cumulative ACK.
        wire::Reader envelope(frame);
        (void)envelope.u8();
        if (envelope.varuint() != state_->epoch) {
          ++state_->stale_frames;
          return {};
        }
        const auto batch = wire::parse_client_requests(frame);
        std::vector<wire::ReliableCommand> economy_feedback;
        bool economy_changed{};
        bool settings_changed{};
        bool name_changed{};
        bool name_rejected{};
        std::string name_error;
        for (const auto& request : batch.records) {
          if (!request.sequence) {
            continue;  // known transient records have no W1 side effect.
          }
          if (request.sequence <= state_->request_ack) {
            ++state_->duplicate_requests;
            continue;
          }
          if (request.sequence != state_->request_ack + 1) {
            ++state_->gap_requests;
            continue;
          }
          // Initialization and telemetry only advance the request receipt.
          // Input is forwarded to the authoritative world after validation.
          if (request.command == client_command::passkey_challenge ||
              request.command == client_command::passkey_create ||
              request.command == client_command::passkey_get) {
            bool authenticated{};
            try {
              if (!sessions_.passkeys_.enabled() || state_->playing) {
                throw std::runtime_error(
                    "Passkey requires the title screen and a configured origin");
              }
              if (request.command == client_command::passkey_challenge) {
                state_->passkey_challenge = auth::Challenge::create();
                economy_feedback.push_back(
                    {++state_->reliable_sequence,
                     wire::passkey_challenge_command(state_->passkey_challenge.bytes)});
              } else {
                const auto challenge = state_->passkey_challenge.consume();
                if (request.command == client_command::passkey_create) {
                  const auto credential = wire::parse_passkey_create(request.payload);
                  auth::verify_registration(sessions_.passkeys_, challenge, credential.public_key,
                                            credential.algorithm, credential.client_data);
                  if (!sessions_.guests_.add_passkey(
                          {auth::base64url(credential.credential_id), state_->identity,
                           auth::base64url(credential.public_key),
                           core::sha256_hex("passkey-user/1:" + state_->identity),
                           credential.algorithm, 0})) {
                    throw std::runtime_error("Passkey registration could not be committed");
                  }
                } else {
                  const auto assertion = wire::parse_passkey_get(request.payload);
                  const auto credential =
                      sessions_.guests_.passkey(auth::base64url(assertion.credential_id));
                  if (!credential || assertion.user_handle != credential->user_handle) {
                    throw std::runtime_error("Unknown Passkey");
                  }
                  const auto counter = auth::verify_assertion(
                      sessions_.passkeys_, challenge, auth::unbase64url(credential->public_key),
                      credential->algorithm, assertion.client_data, assertion.authenticator_data,
                      assertion.signature, credential->sign_count);
                  if (!sessions_.guests_.advance_passkey_counter(credential->credential_id,
                                                                 credential->sign_count, counter)) {
                    throw std::runtime_error("Passkey counter changed");
                  }
                  if (credential->account != state_->identity) {
                    // Preserve this document's reliable stream and every pooled
                    // socket. Its world projection is replaced on the next tick.
                    const auto previous = sessions_.by_identity_.find(state_->identity);
                    if (previous != sessions_.by_identity_.end() &&
                        previous->second.lock() == state_) {
                      sessions_.by_identity_.erase(previous);
                    }
                    sessions_.bind_identity(*state_, credential->account);
                    sessions_.by_identity_[state_->identity] = state_;
                    sessions_.known_accounts_[state_->account] = state_->identity;
                    state_->pending.clear();
                    state_->pending_input.reset();
                    state_->pending_deletions.push_back(region_handle);
                    state_->pending_deletions.push_back(view_handle);
                    state_->wire_handles.clear();
                    state_->last_entities.clear();
                    state_->last_equipment.clear();
                    state_->last_talents.clear();
                    state_->retiring_entities.clear();
                    state_->event_cursor = state_->world ? state_->world->event_cursor() : 0;
                    state_->start_page_pending = true;
                    state_->start_page_map_pending = true;
                    state_->world_baseline = false;
                    state_->receipt_floor = state_->world_tick + 1;
                  }
                  economy_feedback.push_back(
                      {++state_->reliable_sequence, wire::identity_command(state_->identity)});
                  economy_feedback.push_back(
                      {++state_->reliable_sequence,
                       wire::player_settings_command(stored_settings(sessions_.guests_, *state_))});
                }
                authenticated = true;
              }
            } catch (const std::exception&) {
              state_->passkey_challenge.bytes.clear();
              economy_feedback.push_back(
                  {++state_->reliable_sequence,
                   wire::Writer{}.varuint(server_command::passkey_failed).bytes});
              economy_feedback.push_back(
                  {++state_->reliable_sequence,
                   wire::notice_command("Passkey authentication failed. Please try again.")});
            }
            if (authenticated) {
              economy_changed = true;
            }
          }
          if (request.command == client_command::renderer_state) {
            ++state_->renderer_state_requests;
          }
          if (request.command == client_command::renderer_scale) {
            ++state_->scale_telemetry_requests;
          }
          if (request.command == client_command::input) {
            ++state_->input_requests;
            wire::Reader fields(request.payload);
            const auto buttons = fields.varuint();
            if (buttons > std::numeric_limits<std::uint8_t>::max()) {
              throw std::runtime_error("Unsupported input button flags");
            }
            const auto angle = fields.f32();
            const auto distance = fields.f32();
            const auto field3 = fields.u8();
            const auto zoom = fields.f32();
            const sim::PlayerInput input{request.sequence,
                                         static_cast<std::uint8_t>(buttons),
                                         angle,
                                         distance,
                                         field3,
                                         zoom};
            const auto control = core::ConnectionId(
                state_->control_connection != 0 ? state_->control_connection : connection_);
            if (auto* world = state_->world; world != nullptr && state_->life.valid() &&
                                             state_->last_confirmed_tick >= state_->receipt_floor) {
              world->enqueue_input(control, state_->life, input);
            } else if (!state_->life.valid() && state_->receipt_floor == 0) {
              state_->pending_input = input;
            }
          }
          if (request.command == client_command::ready && request.payload == Bytes{1} &&
              !state_->playing) {
            // The native Ready button queues its request with a single 1.
            // Entering the world is the authoritative session transition; it
            // is never inferred from a client-side gate or written into the
            // browser. The next publisher tick commits the spawn records.
            state_->playing = true;
            state_->spawn_pending = true;
            state_->control_connection = connection_;
            if (auto* world = state_->world; world != nullptr) {
              // Effects before the Ready transition are not part of this view.
              state_->event_cursor = world->event_cursor();
              world->enqueue_join(state_->account, core::ConnectionId(connection_));
            }
          }
          if (request.command == client_command::continue_after_death && state_->playing &&
              state_->life.valid()) {
            // Continue precedes the shared leave-run request.
            if (auto* world = state_->world; world != nullptr) {
              const auto* player = world->players().find_life(state_->life);
              if (player != nullptr && player->phase == sim::PlayerPhase::dead) {
                leave_world();
              }
            }
          }
          if (request.command == client_command::leave_run && state_->playing) {
            leave_world();
          }
          if (request.command == client_command::select_map) {
            const auto error = select_start_map(wire::Reader(request.payload).varuint());
            if (!error.empty()) {
              economy_feedback.push_back(
                  {++state_->reliable_sequence,
                   wire::notice_command("Action rejected: " + error)});
            }
          }
          if (request.command == client_command::settings) {
            const auto settings = wire::parse_player_settings(request.payload);
            std::vector<store::SavedLoadout> loadouts;
            bool valid = true;
            for (const auto& saved : settings.loadouts) {
              store::SavedLoadout loadout;
              loadout.index = saved.index;
              loadout.zoom = saved.zoom;
              for (std::uint32_t slot = 0; slot < saved.equipment.size(); ++slot) {
                const auto& item = saved.equipment[slot];
                if (!item.type) continue;
                if (const auto* world = state_->world; world && world->catalog()) {
                  const auto type = content::petal_from_client(item.type);
                  const auto rarity = content::rarity_from_client(item.rarity);
                  if (!type || !rarity || !world->catalog()->petal(*type).rarities[*rarity]) {
                    valid = false;
                  }
                }
                loadout.equipment.push_back({slot, item.type, item.rarity});
              }
              loadouts.push_back(std::move(loadout));
            }
            if (!loadouts.empty() || settings.auto_save) {
              store::EconomyResult outcome;
              if (valid) {
                const auto key = state_->connection_token + ":" + std::to_string(request.sequence);
                outcome = sessions_.guests_.save_settings(state_->identity, key, loadouts,
                                                         settings.auto_save);
              } else {
                outcome.error = "invalid-loadout";
              }
              if (!outcome.error.empty()) {
                economy_feedback.push_back(
                    {++state_->reliable_sequence,
                     wire::notice_command("Action rejected: " + outcome.error)});
              }
              settings_changed = true;
            }
          }
          if (request.command == client_command::nickname) {
            // The original title dialog submits its permanent nickname as one
            // C string. Accept it once, persist it, and project the accepted
            // name through the profile and world entity names.
            wire::Reader fields(request.payload);
            const auto requested = fields.cstring(64);
            if (!fields.empty()) {
              name_error = "invalid-name";
            } else {
              const auto outcome = sessions_.guests_.set_name(state_->identity, requested);
              if (outcome.committed) {
                state_->name = outcome.name;
                state_->profile_version = outcome.version;
                name_changed = true;
                if (auto* world = state_->world; world != nullptr) {
                  world->enqueue_name(state_->account, outcome.name);
                }
              } else {
                name_error = outcome.error;
                name_rejected = true;
              }
            }
          }
          if (request.command == client_command::swap_equipment ||
              request.command == client_command::craft ||
              request.command == client_command::select_loadout ||
              request.command == client_command::equip_from_inventory ||
              request.command == client_command::assign_secondary ||
              request.command == client_command::unequip_to_inventory) {
            wire::Reader fields(request.payload);
            const auto key = state_->connection_token + ":" + std::to_string(request.sequence);
            const auto descriptor = [&](std::uint32_t slot) {
              const auto type = fields.varuint();
              const int rarity = type ? fields.u8() : 0;
              return store::EquipmentEntry{slot, type, rarity};
            };
            store::EconomyResult outcome;
            if (request.command == client_command::craft) {
              const auto selected = fields.varuint();
              const auto observed = fields.varuint();
              const auto item = descriptor(0);
              bool valid = true;
              if (const auto* world = state_->world; world && world->catalog()) {
                const auto type = content::petal_from_client(item.type);
                const auto from = content::rarity_from_client(item.rarity);
                const auto to = content::rarity_from_client(item.rarity + 1);
                valid = type && from && to && world->catalog()->petal(*type).rarities[*from] &&
                        world->catalog()->petal(*type).rarities[*to];
              }
              if (valid) {
                std::mt19937 random(std::random_device{}());
                outcome = sessions_.guests_.craft(
                    state_->identity, key, item.type, item.rarity, selected, observed, [&] {
                      return store::CraftRoll{
                          std::generate_canonical<double, 32>(random),
                          std::uniform_int_distribution<std::uint32_t>(1, 4)(random)};
                    });
              } else {
                outcome.error = "invalid-craft";
              }
              // Native craft result: bool, source descriptor, outputs, consumed.
              // The following profile supplies the authoritative absolute inventory.
              auto result = wire::Writer{}
                                .varuint(server_command::craft_result)
                                .u8(outcome.success ? 1 : 0)
                                .varuint(item.type);
              if (item.type) {
                result.u8(static_cast<std::uint8_t>(item.rarity));
              }
              result.varuint(outcome.produced).varuint(outcome.consumed);
              economy_feedback.push_back({++state_->reliable_sequence, result.bytes});
            } else {
              std::vector<store::EquipmentEntry> items;
              std::optional<std::uint32_t> loadout_index;
              if (request.command == client_command::select_loadout) {
                loadout_index = fields.u8();
                for (std::uint32_t slot = 0; slot < 20; ++slot) {
                  const auto item = descriptor(slot);
                  if (item.type) {
                    items.push_back(item);
                  }
                }
                // Empty saved loadouts still need an explicit empty descriptor.
                if (items.empty()) {
                  items.push_back({0, 0, 0});
                }
              } else {
                const auto slot = fields.u8();
                items.push_back(descriptor(slot));
                if (request.command == client_command::swap_equipment) {
                  const auto other = fields.u8();
                  items.push_back(descriptor(other));
                }
              }
              bool valid = true;
              if (const auto* world = state_->world; world && world->catalog()) {
                for (const auto& item : items) {
                  if (!item.type) {
                    continue;
                  }
                  const auto type = content::petal_from_client(item.type);
                  const auto rarity = content::rarity_from_client(item.rarity);
                  if (!type || !rarity || !world->catalog()->petal(*type).rarities[*rarity]) {
                    valid = false;
                  }
                }
              }
              if (valid) {
                outcome = sessions_.guests_.change_equipment(state_->identity, key,
                                                             equipment_operation(request.command),
                                                             items, loadout_index);
              } else {
                outcome.error = "invalid-equipment";
              }
              refresh_equipment();
            }
            economy_changed = true;
            if (!outcome.error.empty()) {
              economy_feedback.push_back(
                  {++state_->reliable_sequence,
                   wire::notice_command("Action rejected: " + outcome.error)});
            }
          }
          if (request.command == client_command::buy_talent ||
              request.command == client_command::refund_talent ||
              request.command == client_command::reset_talents) {
            std::optional<std::uint32_t> talent;
            if (request.command != client_command::reset_talents) {
              talent = wire::Reader(request.payload).varuint();
            }
            const auto key = state_->connection_token + ":" + std::to_string(request.sequence);
            const auto outcome = sessions_.guests_.change_talents(
                state_->identity, key, talent, request.command != client_command::refund_talent);
            if (outcome.committed) {
              if (state_->world) {
                state_->world->enqueue_talents(state_->account,
                                                sessions_.guests_.talents(state_->identity));
              }
              clear_petal_slots(*state_, state_->pending_deletions);
              refresh_equipment();
            } else {
              economy_feedback.push_back(
                  {++state_->reliable_sequence,
                   wire::notice_command("Action rejected: " + outcome.error)});
            }
            economy_changed = true;
          }
          ++state_->accepted_requests;
          state_->request_ack = request.sequence;
        }
        if (batch.opaque_tail) {
          const auto& request = *batch.opaque_tail;
          state_->last_unsupported_payload = core::hex_encode(request.bytes);
          return unsupported(request.command,
                             "Unsupported reliable request " + std::to_string(request.command) +
                                 " at sequence " + std::to_string(request.sequence));
        }
        if (!name_error.empty()) {
          economy_feedback.push_back(
              {++state_->reliable_sequence, wire::notice_command(name_feedback(name_error))});
        }
        if (settings_changed) {
          economy_feedback.push_back(
              {++state_->reliable_sequence,
               wire::player_settings_command(stored_settings(sessions_.guests_, *state_))});
        }
        if (economy_changed || name_changed || name_rejected) {
          economy_feedback.push_back(
              {++state_->reliable_sequence,
               wire::profile_command(stored_profile(sessions_.guests_, *state_, sessions_.router_))});
          ++sent_;
          state_->profile_version = sessions_.guests_.profile_version(state_->identity);
          state_->sent_profile_version = state_->profile_version;
          state_->profile_delivery_tick = state_->world_tick + 1;
          return {{codec_.encode_server(wire::reliable_frame(state_->epoch, economy_feedback))},
                  false,
                  {}};
        }
        if (!economy_feedback.empty()) {
          ++sent_;
          return {{codec_.encode_server(wire::reliable_frame(state_->epoch, economy_feedback))},
                  false,
                  {}};
        }
        return {};
      }
      case transport::client_world_receipt:
      case transport::client_reliable_receipt: {
        const auto receipt = wire::parse_client_receipt(frame);
        if (receipt.epoch != state_->epoch) {
          ++state_->stale_frames;
          return {};
        }
        // op4 contains an opaque ciphertext header, not a command sequence.
        // op2 confirms a bounded sent tick; neither changes request_ack.
        ++state_->receipts;
        if (frame[0] == transport::client_world_receipt) {
          if (receipt.value < state_->receipt_floor) {
            ++state_->older_receipts;
          } else if (receipt.value > state_->world_tick) {
            ++state_->future_receipts;
          } else if (receipt.value < state_->last_confirmed_tick) {
            ++state_->older_receipts;
          } else {
            state_->last_confirmed_tick = receipt.value;
            if (sessions_.router_ && sessions_.current(state_) && state_->world &&
                !state_->world_progress_pending && state_->world_baseline) {
              sessions_.router_->confirm_projection(state_->account, *state_->world);
            }
          }
          // A bounded transport receipt retires the records it consumed even
          // during departure, when receipt_floor still blocks destination
          // authority. Keeping those records until the destination baseline
          // would fill the projection credit and stall the animation before
          // that baseline could be published.
          if (receipt.value <= state_->world_tick) {
            std::erase_if(state_->pending, [&](const auto& entry) {
              return entry.tick != 0 && entry.tick <= receipt.value;
            });
          }
          if (state_->profile_delivery_tick != 0 &&
              state_->last_confirmed_tick >= state_->profile_delivery_tick) {
            for (const auto& pickup : sessions_.guests_.pending_pickups(state_->identity)) {
              if (pickup.version <= state_->sent_profile_version) {
                sessions_.guests_.acknowledge_pickup(state_->identity, pickup.key);
              }
            }
            if (sessions_.guests_.pending_pickups(state_->identity).empty()) {
              state_->profile_delivery_tick = 0;
            }
          }
        }
        return {};
      }
      default:
        return unsupported((std::uint64_t{1} << 32) + frame[0],
                           "Unsupported client frame " + std::to_string(frame[0]));
    }
  } catch (const std::exception& error) {
    disconnect();
    ++sent_;
    return {{codec_.encode_server(wire::rejection_frame())}, true, error.what()};
  }
}
void Session::sync_world() {
  if (!state_ || !sessions_.router_) {
    return;
  }
  auto* destination = sessions_.router_->world_for(state_->account);
  if (!destination || destination == state_->world) {
    persist_world_progress();
    return;
  }
  if (!state_->playing) {
    for (const auto& [entity, handle] : state_->wire_handles) {
      (void)entity;
      state_->pending_deletions.push_back(handle);
    }
    state_->pending_deletions.insert(state_->pending_deletions.end(), state_->portal_handles.begin(),
                                     state_->portal_handles.end());
    state_->portal_handles.clear();
    clear_petal_slots(*state_, state_->pending_deletions);
    state_->pending_deletions.push_back(region_handle);
    state_->pending_deletions.push_back(view_handle);
    std::sort(state_->pending_deletions.begin(), state_->pending_deletions.end());
    state_->pending_deletions.erase(
        std::unique(state_->pending_deletions.begin(), state_->pending_deletions.end()),
        state_->pending_deletions.end());
    state_->wire_handles.clear();
    state_->last_entities.clear();
    state_->last_equipment.clear();
    state_->last_talents.clear();
    state_->retiring_entities.clear();
    state_->pending.clear();
    state_->pending_input.reset();
    state_->world_baseline = false;
    state_->world = destination;
    const auto spawn = destination->spawn_point();
    state_->entity_x = static_cast<float>(spawn.x);
    state_->entity_y = static_cast<float>(spawn.y);
    state_->life = {};
    state_->body = {};
    state_->follow_pending = false;
    state_->spawn_pending = false;
    state_->start_page_pending = true;
    state_->start_page_map_pending = true;
    state_->transfer_pending = false;
    state_->transfer_animation = LogicalSession::TransferAnimation::none;
    state_->transfer_source_petals.clear();
    state_->receipt_floor = state_->world_tick + 1;
    state_->event_cursor = destination->event_cursor();
    destination->enqueue_talents(state_->account, sessions_.guests_.talents(state_->identity));
    destination->enqueue_level(state_->account,
        world::level_from_experience(sessions_.guests_.experience(state_->identity)));
    destination->enqueue_name(state_->account, state_->name);
    destination->enqueue_loadout(state_->account, world_loadout(state_->equipment));
    if (const auto progress = sessions_.guests_.world_progress(state_->identity);
        progress && !progress->checkpoint_id.empty()) {
      destination->restore_checkpoint(state_->account,
          world::CheckpointProgress{progress->checkpoint_map, progress->checkpoint_id, progress->tier,
                                    progress->last_touched, progress->death_count, progress->eligible});
    }
    state_->world_progress_pending = true;
    persist_world_progress();
    return;
  }
  state_->transfer_source_position = {state_->entity_x, state_->entity_y};
  state_->transfer_source_portal.reset();
  state_->transfer_source_spin_completed = false;
  for (const auto& [identity, operation] : sessions_.router_->operations()) {
    (void)identity;
    if (operation.account == state_->account && operation.source_life == state_->life &&
        operation.committed()) {
      state_->transfer_source_position = operation.source_position;
      state_->transfer_source_portal = operation.source_portal;
      state_->transfer_source_spin_completed = operation.source_spin_completed;
      break;
    }
  }
  const auto previous_body = state_->last_entities.find(state_->body);
  const auto previous_center = previous_body != state_->last_entities.end()
      ? previous_body->second.position : state_->transfer_source_position;
  state_->transfer_source_radius = previous_body != state_->last_entities.end()
      ? previous_body->second.radius : 25;
  state_->transfer_source_flags = previous_body != state_->last_entities.end()
      ? (previous_body->second.appearance_flags & ~3u) |
            (previous_body->second.attack ? 1u : 0u) | (previous_body->second.defend ? 2u : 0u)
      : 0;
  state_->transfer_petal_speed = state_->world->combat_rules().orbit_speed;
  if (const auto* moved = destination->players().find_account(state_->account)) {
    state_->transfer_petal_speed += destination->talent_stats(state_->account).rotation - 2.5 +
        destination->player_stats(moved->life).orbit_speed_multiplier - 1;
  }
  if (const auto* equipped = destination->loadout(state_->account)) {
    const auto yin_yang = std::count_if(
        equipped->begin(), equipped->begin() + destination->talent_stats(state_->account).slots,
        [](const auto& slot) { return slot.kind == world::Petal::yin_yang; });
    if (yin_yang % 2) state_->transfer_petal_speed = -state_->transfer_petal_speed;
  }
  state_->transfer_source_petals.clear();
  for (const auto& [entity, handle] : state_->wire_handles) {
    state_->pending_deletions.push_back(handle);
    const auto cached = state_->last_entities.find(entity);
    if (cached != state_->last_entities.end() &&
        cached->second.kind == world::EntityKind::petal &&
        cached->second.owner_life == state_->life) {
      state_->transfer_source_petals.push_back(
          {handle, cached->second.position - previous_center, cached->second.radius,
           wire_angle(cached->second)});
    }
  }
  state_->pending_deletions.insert(state_->pending_deletions.end(), state_->portal_handles.begin(),
                                   state_->portal_handles.end());
  state_->portal_handles.clear();
  clear_petal_slots(*state_, state_->pending_deletions);
  state_->pending_deletions.push_back(state_->entity_handle);
  state_->pending_deletions.push_back(view_handle);
  state_->pending_deletions.push_back(region_handle);
  std::sort(state_->pending_deletions.begin(), state_->pending_deletions.end());
  std::erase_if(state_->pending_deletions, [](auto handle) { return handle == 0; });
  state_->pending_deletions.erase(
      std::unique(state_->pending_deletions.begin(), state_->pending_deletions.end()),
      state_->pending_deletions.end());
  // Never replay source-map state into the new map or authorize it with an old
  // receipt. Tick and reliable command sequence remain monotonic on the socket.
  state_->pending.clear();
  state_->last_confirmed_tick = 0;
  // Departure receipts must not authorize destination input or close
  // the operation. Install the real floor when publishing its baseline.
  state_->receipt_floor = std::numeric_limits<std::uint32_t>::max();
  state_->wire_handles.clear();
  state_->last_entities.clear();
  state_->last_equipment.clear();
  state_->last_talents.clear();
  state_->retiring_entities.clear();
  state_->pending_input.reset();
  state_->world_baseline = false;
  state_->transfer_pending = true;
  state_->transfer_source_handle = state_->entity_handle;
  state_->transfer_animation = LogicalSession::TransferAnimation::queued;
  state_->world = destination;
  destination->enqueue_talents(state_->account, sessions_.guests_.talents(state_->identity));
  destination->enqueue_level(
      state_->account, world::level_from_experience(sessions_.guests_.experience(state_->identity)));
  state_->world_progress_pending = true;
  if (const auto* player = destination->players().find_account(state_->account)) {
    if (state_->life != player->life) {
      if (state_->entity_handle > std::numeric_limits<std::uint32_t>::max() - 32768) {
        throw std::runtime_error("Player wire generation exhausted");
      }
      state_->entity_handle += 32768;
    }
    state_->life = player->life;
    state_->body = player->body;
    state_->follow_pending = true;
  }
  persist_world_progress();

  state_->event_cursor = destination->event_cursor();
}
void Session::persist_world_progress() {
  if (!state_ || !state_->world || !state_->world_progress_pending || !sessions_.current(state_)) {
    return;
  }
  if (const auto* checkpoint = state_->world->checkpoint_progress(state_->account)) {
    state_->world_progress_pending = !sessions_.commit_checkpoint(state_->account, *checkpoint);
    return;
  }
  try {
    sessions_.guests_.save_world_progress(
        state_->identity,
        store::WorldProgress{state_->world->map().map_id(), "", "", 0, 0, 0, true});
    state_->world_progress_pending = false;
  } catch (const std::exception&) {
    // Ownership remains unique in memory. Retain Active and retry persistence
    // on following ticks; a receipt must not mark an unsaved transfer complete.
  }
}
std::string Session::request_transfer(std::string map, std::string warp, std::string operation) {
  if (!state_ || !state_->playing || !sessions_.current(state_) || !sessions_.router_) {
    return "{\"status\":\"rejected\",\"reason\":\"no-current-life\"}";
  }
  const auto result = sessions_.router_->transfer(
      state_->account, core::ConnectionId(state_->control_connection), state_->life, std::move(map),
      std::move(warp), std::move(operation));
  sync_world();
  return "{\"status\":\"" + std::string(transfer_phase_name(result.phase)) + "\",\"operation\":\"" +
         result.key + "\",\"replayed\":" + (result.replayed ? "true" : "false") + ",\"mapId\":\"" +
         state_->world->map().map_id() +
         "\",\"worldInstance\":" + std::to_string(state_->world->id().value()) + ",\"reason\":\"" +
         result.reason + "\"}";
}
bool Session::position_at_warp(std::uint32_t object) {
  return state_ && sessions_.router_ && sessions_.current(state_) &&
         sessions_.router_->position_at_warp(state_->account, object);
}
bool Session::position_at_checkpoint(std::uint32_t object) {
  if (!state_ || !state_->world || !sessions_.current(state_)) {
    return false;
  }
  const auto* player = state_->world->players().find_account(state_->account);
  if (!player || player->phase != sim::PlayerPhase::alive) {
    return false;
  }
  for (const auto& checkpoint : state_->world->map().checkpoints()) {
    if (!checkpoint.id.ends_with("/" + std::to_string(object))) {
      continue;
    }
    if (state_->world->map().blocked(checkpoint.center, 25)) {
      return false;
    }
    auto* body = state_->world->bodies().find(player->body);
    if (!body) {
      return false;
    }
    body->position = checkpoint.center;
    return true;
  }
  return false;
}
bool Session::prepare_rescue(Session& target) {
  if (!state_ || !target.state_ || !state_->world || state_->world != target.state_->world) {
    return false;
  }
  auto* world = state_->world;
  const auto* rescuer = world->players().find_account(state_->account);
  const auto* victim = world->players().find_account(target.state_->account);
  if (!rescuer || !victim || rescuer->phase != sim::PlayerPhase::alive ||
      victim->phase != sim::PlayerPhase::alive) {
    return false;
  }
  const auto* victim_body = std::as_const(*world).bodies().find(victim->body);
  auto* rescuer_body = world->bodies().find(rescuer->body);
  if (!victim_body || !rescuer_body) {
    return false;
  }
  const auto position = victim_body->position + core::Vec2{80, 0};
  if (world->map().blocked(position, 25)) {
    return false;
  }
  rescuer_body->position = position;
  world::Loadout equipment{};
  equipment[0] = {*world::petal_from_sid("yggdrasil"), *world::rarity_from_client(4)};
  world->enqueue_loadout(state_->account, equipment);
  state_->equipment = {};
  state_->equipment[0] = {world::client_petal(equipment[0].kind), 4};
  world->enqueue_kill(victim->life);
  return true;
}
Result Session::tick_world() {
  std::size_t retained_records{};
  std::size_t retained_bytes{};
  for (const auto& entry : state_->pending) {
    retained_records += entry.records.size() + entry.deleted.size();
    retained_bytes += entry.deleted.size() * sizeof(std::uint32_t);
    for (const auto& record : entry.records) retained_bytes += record.size();
    for (const auto& command : entry.commands) retained_bytes += command.size();
  }
  // A wide Antennae view can fill the consumer's next frame by itself. Wait
  // for its cumulative receipt before generating more work, leaving all
  // projection caches and event cursors untouched. The next projection then
  // describes the latest authority instead of retaining obsolete deltas.
  // One complete view is always admitted, so the bound is this credit plus
  // one world-capacity-limited projection, regardless of receipt latency.
  if (state_->pending.size() >= 32 || retained_records >= 8192 ||
      retained_bytes >= 256 * 1024) {
    if (state_->world_tick == std::numeric_limits<std::uint32_t>::max()) {
      throw std::runtime_error("World tick exhausted");
    }
    const auto tick = ++state_->world_tick;
    std::vector<Bytes> frames;
    append_profile_update(frames, tick);
    const std::array<Bytes, 1> clock{world_clock_record()};
    frames.push_back(codec_.encode_server(
        wire::snapshot_frame(state_->epoch, tick, state_->request_ack, {}, clock)));
    sent_ += frames.size();
    return {std::move(frames), false, {}};
  }
  auto* world = state_->world;
  std::vector<Bytes> records;
  std::vector<Bytes> commands;
  if (state_->transfer_animation == LogicalSession::TransferAnimation::queued) {
    state_->transfer_animation_started = std::chrono::steady_clock::now();
    if (state_->transfer_source_spin_completed) {
      state_->transfer_animation_started -= std::chrono::milliseconds(1000);
      // Publish the final authoritative source endpoint even if the last
      // simulation tick moved after the last ordinary source projection.
      append_transfer_motion(*state_, 0, records);
    } else {
      records.push_back(wire::warp_spin_delta(state_->transfer_source_handle,
                                               state_->transfer_source_flags));
    }
    state_->transfer_animation = LogicalSession::TransferAnimation::spinning;
  }
  if (state_->transfer_animation == LogicalSession::TransferAnimation::retiring) {
    records.push_back(wire::warp_departed_delta(state_->transfer_source_handle,
                                                 state_->transfer_source_flags));
    state_->transfer_animation = LogicalSession::TransferAnimation::departing;
  }
  const auto animation_elapsed =
      std::chrono::steady_clock::now() - state_->transfer_animation_started;
  if (state_->transfer_animation == LogicalSession::TransferAnimation::spinning &&
      !state_->transfer_source_spin_completed) {
    append_transfer_motion(*state_,
        std::min(1.0, std::chrono::duration<double>(animation_elapsed).count()), records);
  }
  if (state_->transfer_animation == LogicalSession::TransferAnimation::spinning &&
      animation_elapsed >= std::chrono::milliseconds(1000)) {
    records.push_back(wire::warp_departure_delta(state_->transfer_source_handle,
                                                  state_->transfer_source_flags));
    commands.push_back(wire::warp_transition_command(true));
    for (const auto& petal : state_->transfer_source_petals) {
      records.push_back(wire::health_delta(petal.handle, 0, 1));
      records.push_back(wire::entity_render_flags_delta(petal.handle, 1));
    }
    state_->transfer_source_petals.clear();
    // The recording clears field67 with the disappearance update, while its
    // independent camera coordinates remain at the departure location.
    records.push_back(wire::view_delta(view_handle, 0));
    state_->transfer_animation = LogicalSession::TransferAnimation::retiring;
  }
  const bool departing =
      state_->transfer_animation == LogicalSession::TransferAnimation::spinning ||
      state_->transfer_animation == LogicalSession::TransferAnimation::retiring ||
      (state_->transfer_animation == LogicalSession::TransferAnimation::departing &&
       animation_elapsed < std::chrono::milliseconds(2040));
  if (state_->transfer_animation == LogicalSession::TransferAnimation::departing && !departing) {
    state_->transfer_animation = LogicalSession::TransferAnimation::none;
    state_->receipt_floor = state_->world_tick + 1;
  }
  if (const auto* record = world->players().find_account(state_->account)) {
    if (state_->life.valid() && state_->life != record->life) {
      if (state_->entity_handle > std::numeric_limits<std::uint32_t>::max() - 32768) {
        throw std::runtime_error("Player wire generation exhausted");
      }
      state_->entity_handle += 32768;
      state_->follow_pending = true;
      state_->pending_input.reset();
      state_->last_confirmed_tick = 0;
      state_->receipt_floor = state_->world_tick + 1;
    }
    state_->life = record->life;
    state_->body = record->body;
  }
  if (state_->pending_input && state_->life.valid() &&
      state_->last_confirmed_tick >= state_->receipt_floor) {
    world->enqueue_input(core::ConnectionId(state_->control_connection), state_->life,
                         *state_->pending_input);
    state_->pending_input.reset();
  }
  struct FeedbackEvent {
    world::WorldEvent event;
    std::uint32_t handle{};
    double max_health{};
    world::EntityKind kind{world::EntityKind::projectile};
  };
  std::vector<FeedbackEvent> feedback_events;
  for (auto next = world->events_after(state_->event_cursor); next != world->events().end(); ++next) {
    const auto& event = *next;
    const bool instant_heal = event.value > 0 &&
        (event.cause == "petal-heal" || event.cause == "fang-heal" || event.cause == "lifesteal");
    if (event.type != "health-change" || (event.value >= 0 && !instant_heal)) {
      continue;
    }
    FeedbackEvent feedback{event};
    if (const auto known = state_->wire_handles.find(event.entity);
        known != state_->wire_handles.end()) {
      feedback.handle = known->second;
    }
    if (const auto cached = state_->last_entities.find(event.entity);
        cached != state_->last_entities.end()) {
      feedback.max_health = cached->second.max_health;
      feedback.kind = cached->second.kind;
    }
    feedback_events.push_back(std::move(feedback));
  }
  // A natural entrance already spent its cancelable 1000 ms in the source
  // simulation. Direct developer transfers retain that spin as presentation;
  // both paths keep the source image through native fade/view closure (~1040 ms).
  std::vector<std::uint32_t> deleted;
  if (!departing) {
    deleted = std::move(state_->pending_deletions);
    state_->pending_deletions.clear();
    // Deletions precede records in the snapshot. A destination baseline can
    // therefore use the source slots with newer generations in the same tick.
    recycle_wire_handles(*state_, deleted);
  }
  const auto* player = world->players().find_life(state_->life);
  // The client follows the zero-health body until the player leaves the run.
  if (!departing && player != nullptr &&
      std::as_const(*world).bodies().find(player->body) != nullptr) {
    if (!state_->world_baseline || state_->spawn_pending) {
      records = world_baseline_records(*state_, state_->transfer_pending);
      if (state_->transfer_pending) {
        commands.push_back(wire::warp_transition_command(false));
      }
      state_->transfer_pending = false;
      state_->spawn_pending = false;
    } else {
      records = world_delta_records(*state_);
      deleted.insert(deleted.end(), state_->pending_deletions.begin(),
                     state_->pending_deletions.end());
      state_->pending_deletions.clear();
    }
  }
  if (!departing) {
    for (auto next = world->events_after(state_->event_cursor); next != world->events().end(); ++next) {
      const auto& event = *next;
      if (event.type == "lightning-arc" &&
          (state_->last_entities.contains(event.entity) ||
           state_->last_entities.contains(event.attacker))) {
        commands.push_back(wire::lightning_arc_command(
            static_cast<float>(event.source_position.x), static_cast<float>(event.source_position.y),
            static_cast<float>(event.position.x), static_cast<float>(event.position.y)));
      }
      if (event.type == "damage-dodged" && event.cause == "evasion") {
        const auto target = state_->last_entities.find(event.entity);
        const auto handle = state_->wire_handles.find(event.entity);
        if (target != state_->last_entities.end() && handle != state_->wire_handles.end()) {
          const auto kind = target->second.kind;
          if (kind == world::EntityKind::player || kind == world::EntityKind::mob) {
            commands.push_back(wire::combat_number_command(handle->second, 0,
                kind == world::EntityKind::player ? 5 : 4));
          }
        }
      }
    }
  }
  if (state_->world_tick == std::numeric_limits<std::uint32_t>::max()) {
    throw std::runtime_error("World tick exhausted");
  }
  const auto tick = ++state_->world_tick;
  std::vector<Bytes> frames;
  append_profile_update(frames, tick);
  std::set<std::uint32_t> flashed;
  for (auto& pending : feedback_events) {
    if (!pending.handle) {
      if (const auto known = state_->wire_handles.find(pending.event.entity);
          known != state_->wire_handles.end()) {
        pending.handle = known->second;
      }
    }
    if (!pending.max_health) {
      if (const auto cached = state_->last_entities.find(pending.event.entity);
          cached != state_->last_entities.end()) {
        pending.max_health = cached->second.max_health;
        pending.kind = cached->second.kind;
      }
    }
    if (!pending.handle || pending.max_health <= 0) {
      continue;
    }
    if (pending.event.value < 0) {
      const auto damage = pending.event.hit_damage > 0 ? pending.event.hit_damage
                                                       : -pending.event.value;
      // Both Sewers recordings omit numeric flower damage, while retaining
      // native Evade and healing labels. Mob damage retains its original color.
      if (pending.kind == world::EntityKind::mob) {
        const auto kind = pending.event.damage_kind == world::DamageKind::poison ? 1
                        : pending.event.damage_kind == world::DamageKind::lightning ? 2 : 0;
        commands.push_back(wire::combat_number_command(pending.handle, damage, kind));
      }
      // Recorded snapshots keep every damage number, but flash each target
      // only for its first hit in that projection (before later hits merge).
      // Command58 also shakes the followed flower's camera. Continuous poison
      // uses effect50's purple state rather than an impact pulse every tick.
      if (pending.event.damage_kind != world::DamageKind::poison &&
          flashed.insert(pending.handle).second) {
        commands.push_back(wire::hit_flash_command(pending.handle, damage, pending.max_health));
      }
    } else if (pending.kind == world::EntityKind::player || pending.kind == world::EntityKind::mob) {
      commands.push_back(wire::healing_number_command(pending.handle, pending.event.value));
    }
  }
  if (!records.empty() || !deleted.empty() || !commands.empty()) {
    state_->last_projection_tick = tick;
    state_->pending.push_back({records, deleted, tick, commands});
  }
  state_->event_cursor = world->event_cursor();
  // Clocks are replaced in every live snapshot, so a resume needs only the
  // retained entity changes and the next current clock, not old clock deltas.
  records.push_back(world_clock_record());
  // Like the recordings, combat commands follow the entity block in the same
  // snapshot. Its tick tag suppresses effects when the projection is replayed.
  frames.push_back(codec_.encode_server(
      wire::snapshot_frame(state_->epoch, tick, state_->request_ack, deleted, records, commands)));
  // Retained projections replay in their original tick order. Later full
  // records use a new generation, so even a delayed old delete cannot remove
  // a slot's new occupant in the original client.
  recycle_wire_handles(*state_, deleted);
  sent_ += frames.size();
  return {std::move(frames), false, {}};
}

void Session::append_profile_update(std::vector<Bytes>& frames, std::uint32_t tick) {
  state_->profile_version = sessions_.guests_.profile_version(state_->identity);
  if (state_->profile_version == state_->sent_profile_version) return;
  std::vector<wire::ReliableCommand> commands;
  for (const auto& pickup : sessions_.guests_.pending_pickups(state_->identity)) {
    if (pickup.version > state_->sent_profile_version && pickup.version <= state_->profile_version) {
      commands.push_back({++state_->reliable_sequence,
                          wire::pickup_notice_command(pickup.type, pickup.rarity,
                                                      static_cast<std::uint32_t>(pickup.count))});
    }
  }
  commands.push_back({++state_->reliable_sequence,
                      wire::profile_command(stored_profile(sessions_.guests_, *state_, sessions_.router_))});
  frames.push_back(codec_.encode_server(wire::reliable_frame(state_->epoch, commands)));
  state_->sent_profile_version = state_->profile_version;
  state_->profile_delivery_tick = tick;
}

Result Session::resume_world() {
  // Every projection-bearing snapshot belongs to one physical TCP stream.
  // Taking over an existing pool must establish the same replay/rebuild barrier
  // as reconnecting after the last socket closed, before emitting new ticks.
  state_->publisher_connection = connection_;
  // A closed socket may have queued a projection the client never read.
  // Empty ticks alone cannot repair a missed delta/delete/generation, so
  // an unconfirmed projection is replayed or rebuilt below. Reliable
  // identity/profile commands remain one-time effects.
  const auto next_tick = [this] {
    if (state_->world_tick == std::numeric_limits<std::uint32_t>::max()) {
      throw std::runtime_error("World tick exhausted");
    }
    return ++state_->world_tick;
  };
  if (state_->last_confirmed_tick < state_->last_projection_tick) {
    // A consumer that confirmed a tick keeps its retained world, so the
    // resume replays the unconfirmed projections with their original
    // ticks and in commit order. The native reader skips an already-read
    // tick, including when the previous publisher delivered it before its
    // receipt arrived. A new tick for an old record would apply it twice.
    std::vector<Bytes> replay;
    if (state_->last_confirmed_tick >= 1 && !state_->pending.empty()) {
      for (const auto& entry : state_->pending) {
        replay.push_back(wire::snapshot_frame(state_->epoch, entry.tick, state_->request_ack,
                                              entry.deleted, entry.records, entry.commands));
      }
      // A fresh heartbeat acknowledges this physical socket after every
      // retained projection has been queued on its ordered stream.
      replay.push_back(
          wire::snapshot_frame(state_->epoch, next_tick(), state_->request_ack, {}, {}));
      ++state_->resync_count;
    } else {
      // Nothing was confirmed, so the consumer may hold no world at all.
      // Delete every handle this world can own and reinstall the current
      // state; the original delete path refuses generations the consumer
      // never held, so the rebuild is safe in both cases.
      const bool reset_transition = state_->transfer_pending ||
          std::any_of(state_->pending.begin(), state_->pending.end(),
                      [](const auto& entry) { return !entry.commands.empty(); });
      state_->pending.clear();
      // current_world_records already installs the spawned player when
      // the session crossed Ready, so a queued spawn must not duplicate
      // that full record on the next publisher tick.
      state_->spawn_pending = false;
      state_->start_page_pending = false;
      state_->start_page_map_pending = false;
      ++state_->full_resyncs;
      ++state_->resync_count;
      state_->last_projection_tick = next_tick();
      std::vector<std::uint32_t> rebuild_deleted{32769, 65537, 32770, 32771,
                                                 state_->entity_handle};
      rebuild_deleted.insert(rebuild_deleted.end(), state_->pending_deletions.begin(),
                             state_->pending_deletions.end());
      state_->pending_deletions.clear();
      state_->transfer_pending = false;
      state_->transfer_animation = LogicalSession::TransferAnimation::none;
      state_->transfer_source_petals.clear();
      state_->receipt_floor = state_->world_tick;
      rebuild_deleted.insert(rebuild_deleted.end(), state_->portal_handles.begin(),
                            state_->portal_handles.end());
      state_->portal_handles.clear();
      for (const auto& [entity, handle] : state_->wire_handles) {
        (void)entity;
        rebuild_deleted.push_back(handle);
      }
      clear_petal_slots(*state_, rebuild_deleted);
      state_->wire_handles.clear();
      state_->last_entities.clear();
      state_->last_equipment.clear();
      state_->last_talents.clear();
      state_->retiring_entities.clear();
      recycle_wire_handles(*state_, rebuild_deleted);
      auto rebuilt = current_world_records(*state_);
      if (auto* world = state_->world;
          world != nullptr && state_->playing && !state_->fixture_mode) {
        rebuilt = world_baseline_records(*state_, true);
      }
      replay.push_back(wire::snapshot_frame(
          state_->epoch, state_->world_tick, state_->request_ack, rebuild_deleted, rebuilt,
          reset_transition ? std::vector<Bytes>{wire::warp_transition_command(false)}
                           : std::vector<Bytes>{}));
    }
    if (state_->profile_delivery_tick != 0) {
      const std::array<wire::ReliableCommand, 1> profile{{
          {++state_->reliable_sequence, wire::profile_command(stored_profile(
                                            sessions_.guests_, *state_, sessions_.router_))},
      }};
      replay.insert(replay.begin(), wire::reliable_frame(state_->epoch, profile));
      state_->profile_delivery_tick = state_->world_tick;
    }
    // The stateful codec must see exactly the order delivered on this
    // physical socket, including the profile prepended above.
    for (auto& logical_frame : replay) {
      logical_frame = codec_.encode_server(logical_frame);
    }
    sent_ += replay.size();
    return {std::move(replay), false, {}};
  }
  // The consumer confirmed everything sent so far; it only needs the
  // next ordered tick to continue its retained world.
  ++sent_;
  return {{codec_.encode_server(
              wire::snapshot_frame(state_->epoch, next_tick(), state_->request_ack, {}, {}))},
          false,
          {}};
}

bool Session::publishes() const {
  return identified_ && !closed_ && !state_->connections.empty() &&
         *state_->connections.begin() == connection_;
}
Result Session::tick() {
  // Only one socket publishes this group's ordered world stream. Other open
  // sockets still accept the client's round-robin reliable requests.
  if (!publishes()) {
    return {};
  }
  if (!sessions_.current(state_)) {
    // A replaced document stays connected but read-only. It still receives
    // empty ordered snapshots so its original transport does not time out and
    // reconnect into a fresh group, where it would steal authority back from
    // the newer document; no world state is projected to it.
    if (state_->world_tick == std::numeric_limits<std::uint32_t>::max()) {
      return {};
    }
    ++sent_;
    return {{codec_.encode_server(wire::snapshot_frame(state_->epoch, ++state_->world_tick,
                                                       state_->request_ack, {}, {}))},
            false,
            {}};
  }
  sync_world();
  if (state_->publisher_connection != connection_) {
    return resume_world();
  }
  if (state_->start_page_pending) {
    if (state_->world_tick == std::numeric_limits<std::uint32_t>::max()) {
      throw std::runtime_error("World tick exhausted");
    }
    // f1501 retains the ECS and reliable stream. Remove the old projection
    // and clear follow in one tick, preserving its existing region and view.
    std::vector<Bytes> records{
        wire::camera_delta(view_handle, state_->entity_x, state_->entity_y),
        wire::view_delta(view_handle, 0, ready_view_flags),
    };
    std::vector<Bytes> commands;
    if (state_->transfer_pending || state_->start_page_map_pending) {
      // Leaving during departure deletes the retained source region/view too.
      records = start_page_records(*state_);
      if (state_->transfer_pending) commands.push_back(wire::warp_transition_command(false));
      state_->transfer_pending = false;
      state_->start_page_map_pending = false;
    }
    auto deleted = std::move(state_->pending_deletions);
    state_->pending_deletions.clear();
    state_->start_page_pending = false;
    const auto tick = ++state_->world_tick;
    state_->last_projection_tick = tick;
    state_->pending.push_back({records, deleted, tick, commands});
    std::vector<Bytes> frames;
    append_profile_update(frames, tick);
    frames.push_back(codec_.encode_server(wire::snapshot_frame(
        state_->epoch, tick, state_->request_ack, deleted, records, commands)));
    recycle_wire_handles(*state_, deleted);
    sent_ += frames.size();
    return {std::move(frames), false, {}};
  }
  if (state_->world != nullptr && state_->playing && !state_->fixture_mode) {
    return tick_world();
  }
  if (state_->world_tick == std::numeric_limits<std::uint32_t>::max()) {
    disconnect();
    return {{}, true, "World tick exhausted"};
  }
  if (state_->spawn_pending) {
    // Commit the start-page -> world transition as one authoritative
    // projection. It is retained for a resume that never read this tick, and
    // its tick is newer than every empty start-page tick.
    auto records = spawned_world_records(*state_);
    std::size_t backlog{};
    for (const auto& entry : state_->pending) {
      backlog += entry.records.size() + entry.deleted.size();
    }
    if (state_->pending.size() >= 16 || backlog + records.size() > 64) {
      throw std::logic_error("Unconfirmed projection backlog exceeded");
    }
    state_->spawn_pending = false;
    const auto tick = ++state_->world_tick;
    state_->last_projection_tick = tick;
    state_->pending.push_back({records, {}, tick});
    ++sent_;
    return {{codec_.encode_server(
                wire::snapshot_frame(state_->epoch, tick, state_->request_ack, {}, records))},
            false,
            {}};
  }
  const auto tick = ++state_->world_tick;
  std::vector<Bytes> frames;
  append_profile_update(frames, tick);
  frames.push_back(codec_.encode_server(
      wire::snapshot_frame(state_->epoch, tick, state_->request_ack, {}, {})));
  sent_ += frames.size();
  return {std::move(frames), false, {}};
}
Result Session::notice(std::string message) {
  if (!publishes()) {
    throw std::logic_error("Notice requires the publishing session");
  }
  const std::array<wire::ReliableCommand, 1> commands{{
      {++state_->reliable_sequence, wire::notice_command(message)},
  }};
  ++sent_;
  return {{codec_.encode_server(wire::reliable_frame(state_->epoch, commands))}, false, {}};
}
Result Session::project(ProjectionStep step) {
  if (state_->world != nullptr) {
    // Development-only projection fixtures from W1 are retained for regression
    // coverage. Entering this mode does not change authoritative world bodies;
    // it only switches this logical session's consumer fixture to the W1
    // records.
    state_->fixture_mode = true;
  }
  const auto phase = static_cast<std::uint8_t>(step);
  if (!publishes() || !state_->playing || phase != state_->projection_phase + 1 || phase > 5 ||
      state_->world_tick == std::numeric_limits<std::uint32_t>::max()) {
    throw std::logic_error("Projection step conflicts with the current logical world");
  }
  std::vector<Bytes> records;
  std::vector<std::uint32_t> deleted;
  if (step == ProjectionStep::delta) {
    state_->entity_x = 20896;
    state_->entity_y = 24400;
    records.push_back(
        wire::position_delta({state_->entity_handle, state_->entity_x, state_->entity_y, 25, 0,
                              state_->name.empty() ? "Local guest" : state_->name, 0}));
    records.push_back(wire::camera_delta(32770, state_->entity_x, state_->entity_y));
  } else if (step == ProjectionStep::deleted) {
    deleted.push_back(state_->entity_handle);
    // Clear the camera's resolved reference in the same authoritative update.
    records.push_back(wire::view_delta(view_handle, 0, 0));
  } else if (step == ProjectionStep::reused) {
    state_->entity_handle = 65537;  // slot 1, generation 2; old handle was 32769.
    state_->entity_x = 20616;
    state_->entity_y = 24360;
    const wire::BasicEntity entity{state_->entity_handle,
                                   state_->entity_x,
                                   state_->entity_y,
                                   25,
                                   0,
                                   state_->name.empty() ? "Local guest" : state_->name,
                                   0};
    records = {wire::full_transform_entity(entity, region_handle),
               wire::basic_appearance_delta(entity),
               wire::camera_delta(32770, state_->entity_x, state_->entity_y),
               wire::view_delta(32770, entity.handle, 0)};
  } else if (step == ProjectionStep::old_deleted) {
    deleted.push_back(32769);  // The slot now belongs to generation 2.
  } else {
    // A deliberately stale development fixture must not roll back the
    // original consumer's confirmed generation, position or camera target.
    deleted.push_back(state_->entity_handle);
    records.push_back(
        wire::position_delta({state_->entity_handle, 900, 900, 25, 0,
                              state_->name.empty() ? "Local guest" : state_->name, 0}));
  }
  // Bound the replay backlog independently of the development trigger so a
  // repeated projection cannot grow browser-delivered state without limit.
  std::size_t backlog{deleted.size()};
  for (const auto& entry : state_->pending) {
    backlog += entry.records.size() + entry.deleted.size();
  }
  if (state_->pending.size() >= 16 || backlog + records.size() > 64) {
    throw std::logic_error("Unconfirmed projection backlog exceeded");
  }
  state_->projection_phase = phase;
  ++sent_;
  const auto tick = step == ProjectionStep::stale ? state_->world_tick - 1 : ++state_->world_tick;
  if (step != ProjectionStep::stale) {
    state_->last_projection_tick = tick;
  }
  auto frame = codec_.encode_server(
      wire::snapshot_frame(state_->epoch, tick, state_->request_ack, deleted, records));
  // Keep the committed bytes for a resume that must replay this projection.
  if (step != ProjectionStep::stale) {
    state_->pending.push_back({std::move(records), std::move(deleted), tick});
  }
  return {{std::move(frame)}, false, {}};
}
void Session::forget_confirmation() {
  if (!state_) {
    return;
  }
  state_->last_confirmed_tick = 0;
  state_->pending.clear();
}
std::string Session::diagnostic() const {
  const LogicalSession empty{};
  const auto& state = state_ ? *state_ : empty;
  return "{\"group\":" + std::to_string(state.group) + ",\"mapId\":\"" +
         (state.world ? state.world->map().map_id() : "garden") + "\"" +
         ",\"worldInstance\":" + std::to_string(state.world ? state.world->id().value() : 0) +
         ",\"receiptFloor\":" + std::to_string(state.receipt_floor) +
         ",\"worldProgressPending\":" + (state.world_progress_pending ? "true" : "false") +
         ",\"checkpoint\":" +
         [&]() {
           const auto* progress =
               state.world ? state.world->checkpoint_progress(state.account) : nullptr;
           if (!progress) {
             return std::string("null");
           }
           return "{\"id\":\"" + progress->checkpoint_id + "\",\"mapId\":\"" + progress->map_id +
                  "\",\"tier\":" + std::to_string(progress->tier) +
                  ",\"deathCount\":" + std::to_string(progress->death_count) +
                  ",\"eligible\":" + (progress->eligible ? "true" : "false") + "}";
         }() +
         ",\"identified\":" + std::string(identified_ ? "true" : "false") +
         ",\"received\":" + std::to_string(received_) + ",\"sent\":" + std::to_string(sent_) +
         ",\"tick\":" + std::to_string(state.world_tick) +
         ",\"profileVersion\":" + std::to_string(state.profile_version) +
         ",\"sentProfileVersion\":" + std::to_string(state.sent_profile_version) +
         ",\"profileDeliveryTick\":" + std::to_string(state.profile_delivery_tick) +
         ",\"eventCursor\":" + std::to_string(state.event_cursor) +
         ",\"wireEntities\":" + std::to_string(state.wire_handles.size()) +
         ",\"pendingProjections\":" + std::to_string(state.pending.size()) +
         ",\"currentController\":" +
         std::string(state_ && sessions_.current(state_) ? "true" : "false") +
         ",\"requestAck\":" + std::to_string(state.request_ack) +
         ",\"queuedTick\":" + std::to_string(state.world_tick) +
         ",\"confirmedTick\":" + std::to_string(state.last_confirmed_tick) +
         ",\"lastProjectionTick\":" + std::to_string(state.last_projection_tick) +
         ",\"resyncCount\":" + std::to_string(state.resync_count) +
         ",\"fullResyncs\":" + std::to_string(state.full_resyncs) +
         ",\"acceptedRequests\":" + std::to_string(state.accepted_requests) +
         ",\"inputRequests\":" + std::to_string(state.input_requests) +
         ",\"scaleTelemetryRequests\":" + std::to_string(state.scale_telemetry_requests) +
         ",\"duplicateRequests\":" + std::to_string(state.duplicate_requests) +
         ",\"gapRequests\":" + std::to_string(state.gap_requests) +
         ",\"staleFrames\":" + std::to_string(state.stale_frames) +
         ",\"receipts\":" + std::to_string(state.receipts) +
         ",\"olderReceipts\":" + std::to_string(state.older_receipts) +
         ",\"futureReceipts\":" + std::to_string(state.future_receipts) +
         ",\"physicalConnections\":" + std::to_string(state.connections.size()) +
         ",\"playing\":" + std::string(state.playing ? "true" : "false") +
         ",\"projectionPhase\":" + std::to_string(state.projection_phase) +
         ",\"life\":" + std::to_string(state.life.value()) +
         ",\"bodySlot\":" + std::to_string(state.body.slot) +
         ",\"bodyGeneration\":" + std::to_string(state.body.generation) + ",\"bodyX\":" +
         [&]() {
           if (const auto* world = state.world; world != nullptr && state.body.valid()) {
             if (const auto* body = world->bodies().find(state.body)) {
               return std::to_string(body->position.x);
             }
           }
           return std::string("null");
         }() +
         ",\"playerPhase\":" +
         [&]() {
           if (auto* world = state.world; world != nullptr && state.life.valid()) {
             if (const auto* record = world->players().find_life(state.life)) {
               return std::to_string(static_cast<int>(record->phase));
             }
           }
           return std::string("null");
         }() +
         ",\"attack\":" +
         [&]() {
           if (auto* world = state.world; world != nullptr && state.life.valid()) {
             if (const auto* record = world->players().find_life(state.life)) {
               return std::string(record->attack ? "true" : "false");
             }
           }
           return std::string("null");
         }() +
         ",\"defend\":" +
         [&]() {
           if (auto* world = state.world; world != nullptr && state.life.valid()) {
             if (const auto* record = world->players().find_life(state.life)) {
               return std::string(record->defend ? "true" : "false");
             }
           }
           return std::string("null");
         }() +
         ",\"aimAngle\":" +
         [&]() {
           if (auto* world = state.world; world != nullptr && state.life.valid()) {
             if (const auto* record = world->players().find_life(state.life)) {
               return std::to_string(record->aimAngle);
             }
           }
           return std::string("null");
         }() +
         ",\"aimDistance\":" +
         [&]() {
           if (auto* world = state.world; world != nullptr && state.life.valid()) {
             if (const auto* record = world->players().find_life(state.life)) {
               return std::to_string(record->aimDistance);
             }
           }
           return std::string("null");
         }() +
         ",\"bodyY\":" +
         [&]() {
           if (const auto* world = state.world; world != nullptr && state.body.valid()) {
             if (const auto* body = world->bodies().find(state.body)) {
               return std::to_string(body->position.y);
             }
           }
           return std::string("null");
         }() +
         ",\"entityHandle\":" + std::to_string(state.entity_handle) +
         ",\"entityX\":" + std::to_string(state.entity_x) +
         ",\"entityY\":" + std::to_string(state.entity_y) +
         ",\"rendererStateRequests\":" + std::to_string(state.renderer_state_requests) +
         ",\"unsupportedTypes\":" + std::to_string(state.unsupported.size()) +
         ",\"unsupportedCodes\":[" +
         [&]() {
           std::string codes;
           for (const auto code : state.unsupported) {
             if (!codes.empty()) {
               codes += ',';
             }
             codes += std::to_string(code);
           }
           return codes;
         }() +
         "],\"lastUnsupportedPayload\":\"" + state.last_unsupported_payload + "\"}";
}
}  // namespace florr::app
