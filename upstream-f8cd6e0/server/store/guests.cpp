#include "store/guests.hpp"

#include "core/hash.hpp"
#include "core/level_stats.hpp"
#include "store/password.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace florr::store {
namespace {
// The client uses 64-bit profile XP and also converts it to double for display.
constexpr std::int64_t maximum_experience = (std::int64_t{1} << 53) - 1;

void check(int rc, sqlite3* db) {
  if (rc != SQLITE_OK && rc != SQLITE_DONE && rc != SQLITE_ROW) {
    throw std::runtime_error(sqlite3_errmsg(db));
  }
}
void execute(sqlite3* db, const char* sql) {
  check(sqlite3_exec(db, sql, nullptr, nullptr, nullptr), db);
}
struct Statement {
  sqlite3_stmt* value{};
  Statement(sqlite3* db, const char* sql) {
    check(sqlite3_prepare_v2(db, sql, -1, &value, nullptr), db);
  }
  ~Statement() { sqlite3_finalize(value); }
  void text(sqlite3* db, int index, const std::string& text_value) {
    check(sqlite3_bind_text(value, index, text_value.data(), static_cast<int>(text_value.size()),
                            SQLITE_TRANSIENT),
          db);
  }
  void integer(sqlite3* db, int index, std::int64_t number) {
    check(sqlite3_bind_int64(value, index, number), db);
  }
  void real(sqlite3* db, int index, double number) {
    check(sqlite3_bind_double(value, index, number), db);
  }
  int step(sqlite3* db) {
    const auto rc = sqlite3_step(value);
    check(rc, db);
    return rc;
  }
};
// BEGIN IMMEDIATE serializes drop claims and balance checks across connections.
// Any failure, including a busy writer or failed commit, rolls the work back.
struct Transaction {
  sqlite3* db;
  bool committed{};
  explicit Transaction(sqlite3* database) : db(database) { execute(db, "BEGIN IMMEDIATE"); }
  ~Transaction() {
    if (!committed) {
      sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    }
  }
  void commit() {
    execute(db, "COMMIT");
    committed = true;
  }
};
std::string column_text(sqlite3_stmt* statement, int column) {
  const auto* value = sqlite3_column_text(statement, column);
  const auto length = sqlite3_column_bytes(statement, column);
  return value ? std::string(reinterpret_cast<const char*>(value), static_cast<std::size_t>(length))
               : std::string{};
}
std::string random_token() {
  std::random_device entropy;
  std::string value;
  constexpr char hex[] = "0123456789abcdef";
  for (int i = 0; i < 8; ++i) {
    auto word = entropy();
    for (int j = 0; j < 8; ++j) {
      value += hex[word & 15];
      word >>= 4;
    }
  }
  return value;
}
bool bounded_text(const std::string& value, std::size_t maximum) {
  return !value.empty() && value.size() <= maximum && value.find('\0') == std::string::npos;
}

constexpr char migration_1[] =
    "CREATE TABLE IF NOT EXISTS guests("
    "token TEXT PRIMARY KEY, created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP);";
constexpr char migration_2[] =
    "CREATE TABLE profiles("
    "account TEXT PRIMARY KEY REFERENCES guests(token),"
    "version INTEGER NOT NULL DEFAULT 0 CHECK(typeof(version)='integer' AND version>=0));"
    "INSERT INTO profiles(account) SELECT token FROM guests;"
    "CREATE TABLE inventory("
    "account TEXT NOT NULL REFERENCES guests(token),"
    "type INTEGER NOT NULL CHECK(type BETWEEN 1 AND 65535),"
    "rarity INTEGER NOT NULL CHECK(rarity BETWEEN 0 AND 9),"
    "count INTEGER NOT NULL CHECK(typeof(count)='integer' AND count>=0),"
    "PRIMARY KEY(account,type,rarity));"
    "CREATE TABLE pickup_operations("
    "id INTEGER PRIMARY KEY, drop_key TEXT NOT NULL UNIQUE,"
    "account TEXT NOT NULL REFERENCES guests(token),"
    "fingerprint TEXT NOT NULL, rules_version TEXT NOT NULL,"
    "type INTEGER NOT NULL, rarity INTEGER NOT NULL,"
    "quantity INTEGER NOT NULL CHECK(typeof(quantity)='integer' AND quantity>0),"
    "profile_version INTEGER NOT NULL CHECK(typeof(profile_version)='integer' AND profile_version>0),"
    "balance_after INTEGER NOT NULL CHECK(typeof(balance_after)='integer' AND balance_after>=0),"
    "committed_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP, UNIQUE(account,drop_key));"
    "CREATE TRIGGER pickup_operations_immutable_update BEFORE UPDATE ON pickup_operations "
    "BEGIN SELECT RAISE(ABORT,'Immutable pickup operation'); END;"
    "CREATE TRIGGER pickup_operations_immutable_delete BEFORE DELETE ON pickup_operations "
    "BEGIN SELECT RAISE(ABORT,'Immutable pickup operation'); END;"
    "CREATE TABLE pickup_outbox("
    "operation_id INTEGER PRIMARY KEY REFERENCES pickup_operations(id),"
    "delivered INTEGER NOT NULL DEFAULT 0 CHECK(delivered IN(0,1)));"
    "CREATE TABLE schema_migrations("
    "version INTEGER PRIMARY KEY, checksum TEXT NOT NULL,"
    "applied_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP);";
constexpr char migration_3[] =
    "ALTER TABLE profiles ADD COLUMN starter_granted INTEGER NOT NULL DEFAULT 0 "
    "CHECK(starter_granted IN(0,1));"
    "CREATE TABLE equipment("
    "account TEXT NOT NULL REFERENCES guests(token),"
    "slot INTEGER NOT NULL CHECK(slot BETWEEN 0 AND 19),"
    "type INTEGER NOT NULL CHECK(type BETWEEN 1 AND 65535),"
    "rarity INTEGER NOT NULL CHECK(rarity BETWEEN 0 AND 9),"
    "PRIMARY KEY(account,slot));";

constexpr char migration_4[] =
    "CREATE TABLE economy_operations("
    "account TEXT NOT NULL REFERENCES guests(token), operation_key TEXT NOT NULL,"
    "fingerprint TEXT NOT NULL, version INTEGER NOT NULL, success INTEGER NOT NULL,"
    "produced INTEGER NOT NULL, consumed INTEGER NOT NULL, error TEXT NOT NULL,"
    "committed_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP, PRIMARY KEY(account,operation_key));";

constexpr char migration_5[] = "CREATE TABLE mob_defeats("
                               "account TEXT NOT NULL REFERENCES profiles(account),"
                               "type INTEGER NOT NULL CHECK(type BETWEEN 1 AND 84 AND type<>57),"
                               "rarity INTEGER NOT NULL CHECK(rarity BETWEEN 0 AND 9),"
                               "count INTEGER NOT NULL CHECK(count BETWEEN 1 AND 4294967295),"
                               "PRIMARY KEY(account,type,rarity));";

constexpr char migration_6[] =
    "ALTER TABLE profiles ADD COLUMN experience INTEGER NOT NULL DEFAULT 0 CHECK(experience>=0);"
    "CREATE TABLE mob_defeat_events("
    "key TEXT PRIMARY KEY, account TEXT NOT NULL REFERENCES profiles(account)) WITHOUT ROWID;";

// The original dialog states 3~13 chars from [A-Za-z0-9_-], at least three
// alphanumeric chars and no consecutive _- pair. A nickname is permanent and
// unique; SQLite NOCASE is sufficient because the accepted alphabet is ASCII.
constexpr char migration_7[] =
    "ALTER TABLE profiles ADD COLUMN name TEXT;"
    "CREATE UNIQUE INDEX profiles_name_unique ON profiles(name COLLATE NOCASE) "
    "WHERE name IS NOT NULL;";

constexpr char migration_8[] =
    "CREATE TABLE world_progress("
    "account TEXT PRIMARY KEY REFERENCES guests(token), map_id TEXT NOT NULL,"
    "checkpoint_map TEXT NOT NULL, checkpoint_id TEXT NOT NULL, tier INTEGER NOT NULL,"
    "last_touched INTEGER NOT NULL CHECK(last_touched>=0),"
    "death_count INTEGER NOT NULL CHECK(death_count>=0), eligible INTEGER NOT NULL CHECK(eligible IN(0,1)));";

constexpr char migration_9[] =
    "CREATE TABLE talents("
    "account TEXT NOT NULL REFERENCES profiles(account), id INTEGER NOT NULL,"
    "PRIMARY KEY(account,id));";

constexpr char migration_10[] =
    "CREATE TABLE visited_maps("
    "account TEXT NOT NULL REFERENCES profiles(account), map_id TEXT NOT NULL,"
    "PRIMARY KEY(account,map_id));"
    // Existing World accounts began in Garden before visit history existed.
    "INSERT OR IGNORE INTO visited_maps(account,map_id) SELECT account,'garden' FROM world_progress;"
    "INSERT OR IGNORE INTO visited_maps(account,map_id) "
    "SELECT account,map_id FROM world_progress WHERE length(map_id)>0;"
    "INSERT OR IGNORE INTO visited_maps(account,map_id) "
    "SELECT account,checkpoint_map FROM world_progress WHERE length(checkpoint_map)>0;"
    "CREATE TABLE player_settings("
    "account TEXT PRIMARY KEY REFERENCES profiles(account),"
    "auto_save INTEGER NOT NULL DEFAULT 1 CHECK(auto_save IN(0,1)),"
    "selected_loadout INTEGER CHECK(selected_loadout BETWEEN 0 AND 19));"
    "CREATE TABLE saved_loadouts("
    "account TEXT NOT NULL REFERENCES profiles(account),"
    "loadout_index INTEGER NOT NULL CHECK(loadout_index BETWEEN 0 AND 19),"
    "zoom REAL NOT NULL CHECK(zoom>=0), PRIMARY KEY(account,loadout_index));"
    "CREATE TABLE saved_loadout_equipment("
    "account TEXT NOT NULL, loadout_index INTEGER NOT NULL,"
    "slot INTEGER NOT NULL CHECK(slot BETWEEN 0 AND 19),"
    "type INTEGER NOT NULL CHECK(type BETWEEN 1 AND 118),"
    "rarity INTEGER NOT NULL CHECK(rarity BETWEEN 0 AND 9),"
    "PRIMARY KEY(account,loadout_index,slot),"
    "FOREIGN KEY(account,loadout_index) REFERENCES saved_loadouts(account,loadout_index) "
    "ON DELETE CASCADE);";

constexpr char migration_11[] =
    "CREATE TABLE passkeys("
    "credential_id TEXT PRIMARY KEY, account TEXT NOT NULL REFERENCES profiles(account),"
    "public_key TEXT NOT NULL, user_handle TEXT NOT NULL,"
    "algorithm INTEGER NOT NULL CHECK(algorithm IN(-7,-257)),"
    "sign_count INTEGER NOT NULL DEFAULT 0 CHECK(sign_count BETWEEN 0 AND 4294967295));"
    "CREATE INDEX passkeys_account ON passkeys(account);";

constexpr char migration_12[] =
    "CREATE TABLE guilds("
    "id TEXT PRIMARY KEY, name TEXT NOT NULL, tag TEXT NOT NULL COLLATE NOCASE UNIQUE,"
    "motd TEXT NOT NULL DEFAULT '', leader TEXT NOT NULL,"
    "FOREIGN KEY(id,leader) REFERENCES guild_members(guild_id,account) "
    "DEFERRABLE INITIALLY DEFERRED);"
    "CREATE TABLE guild_members("
    "account TEXT PRIMARY KEY REFERENCES profiles(account),"
    "guild_id TEXT NOT NULL REFERENCES guilds(id) ON DELETE CASCADE,"
    "UNIQUE(guild_id,account));"
    "CREATE INDEX guild_members_guild ON guild_members(guild_id);"
    "CREATE TABLE guild_invites("
    "account TEXT PRIMARY KEY REFERENCES profiles(account),"
    "guild_id TEXT NOT NULL REFERENCES guilds(id) ON DELETE CASCADE,"
    "expires_at INTEGER NOT NULL CHECK(typeof(expires_at)='integer'));"
    "CREATE TABLE blocked_accounts("
    "account TEXT NOT NULL REFERENCES profiles(account),"
    "target TEXT NOT NULL REFERENCES profiles(account), CHECK(account<>target),"
    "PRIMARY KEY(account,target));";

// The original schema 12 deployment predates social preferences. Some later
// schema 12 databases already have this table; retain their saved flags while
// adding it for the deployed guild-only variant. Never rewrite prior checksums.
constexpr char migration_13[] =
    "CREATE TABLE IF NOT EXISTS social_settings("
    "account TEXT PRIMARY KEY REFERENCES profiles(account),"
    "auto_join_squads INTEGER NOT NULL DEFAULT 0 CHECK(auto_join_squads IN(0,1)),"
    "receive_squad_invites INTEGER NOT NULL DEFAULT 1 CHECK(receive_squad_invites IN(0,1)),"
    "local_chat INTEGER NOT NULL DEFAULT 1 CHECK(local_chat IN(0,1)),"
    "whispers INTEGER NOT NULL DEFAULT 1 CHECK(whispers IN(0,1)),"
    "squad_chat INTEGER NOT NULL DEFAULT 1 CHECK(squad_chat IN(0,1)),"
    "guild_chat INTEGER NOT NULL DEFAULT 1 CHECK(guild_chat IN(0,1)));";

constexpr char migration_14[] =
    "ALTER TABLE player_settings ADD COLUMN auto_activate_bonus INTEGER NOT NULL DEFAULT 1 "
    "CHECK(auto_activate_bonus IN(0,1));"
    "CREATE TABLE account_bonus("
    "account TEXT PRIMARY KEY REFERENCES profiles(account),"
    "activated_at REAL NOT NULL CHECK(activated_at>=0),"
    "streak INTEGER NOT NULL CHECK(typeof(streak)='integer' AND streak BETWEEN 1 AND 7));";

constexpr char migration_15[] = "CREATE TABLE account_passwords("
                                "account TEXT PRIMARY KEY REFERENCES profiles(account),"
                                "scheme TEXT NOT NULL CHECK(scheme='scrypt/1'),"
                                "salt TEXT NOT NULL CHECK(length(salt)=32),"
                                "digest TEXT NOT NULL CHECK(length(digest)=64));";

Bonus read_bonus(sqlite3* db, const std::string& token) {
  Statement query(db, "SELECT activated_at,streak FROM account_bonus WHERE account=?1");
  query.text(db, 1, token);
  Bonus result;
  if (query.step(db) == SQLITE_ROW) {
    result.activated_at = sqlite3_column_double(query.value, 0);
    result.streak = static_cast<std::uint32_t>(sqlite3_column_int(query.value, 1));
  }
  return result;
}

core::TalentSet read_talents(sqlite3* db, const std::string& token) {
  Statement query(db, "SELECT id FROM talents WHERE account=?1 ORDER BY id");
  query.text(db, 1, token);
  core::TalentSet result;
  while (query.step(db) == SQLITE_ROW) {
    result.insert(static_cast<std::uint32_t>(sqlite3_column_int(query.value, 0)));
  }
  return result;
}

bool valid_nickname(const std::string& value) {
  if (value.size() < 3 || value.size() > 13) {
    return false;
  }
  std::size_t alphanumeric{};
  char previous{};
  for (const char raw : value) {
    const auto character = static_cast<unsigned char>(raw);
    const bool digit = character >= '0' && character <= '9';
    const bool letter =
        (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z');
    if (!digit && !letter && character != '_' && character != '-') {
      return false;
    }
    if (digit || letter) {
      ++alphanumeric;
    }
    if ((character == '_' || character == '-') && (previous == '_' || previous == '-')) {
      return false;
    }
    previous = static_cast<char>(character);
  }
  return alphanumeric >= 3;
}

std::vector<EquipmentEntry> read_equipment(sqlite3* db, const std::string& token) {
  Statement select(db, "SELECT slot,type,rarity FROM equipment WHERE account=?1 ORDER BY slot");
  select.text(db, 1, token);
  std::vector<EquipmentEntry> result;
  while (select.step(db) == SQLITE_ROW) {
    result.push_back({static_cast<std::uint32_t>(sqlite3_column_int(select.value, 0)),
                      static_cast<std::uint32_t>(sqlite3_column_int(select.value, 1)),
                      sqlite3_column_int(select.value, 2)});
  }
  return result;
}
std::int64_t owned(sqlite3* db, const std::string& token, std::uint32_t type, int rarity) {
  Statement query(db, "SELECT count FROM inventory WHERE account=?1 AND type=?2 AND rarity=?3");
  query.text(db, 1, token);
  query.integer(db, 2, type);
  query.integer(db, 3, rarity);
  return query.step(db) == SQLITE_ROW ? sqlite3_column_int64(query.value, 0) : 0;
}
std::optional<EconomyResult> replay_economy(sqlite3* db, const std::string& token,
                                            const std::string& key,
                                            const std::string& fingerprint) {
  Statement query(db, "SELECT fingerprint,version,success,produced,consumed,error "
                      "FROM economy_operations WHERE account=?1 AND operation_key=?2");
  query.text(db, 1, token);
  query.text(db, 2, key);
  if (query.step(db) != SQLITE_ROW) {
    return std::nullopt;
  }
  if (column_text(query.value, 0) != fingerprint) {
    return EconomyResult{false, false, false, 0, 0, 0, "operation-conflict"};
  }
  return EconomyResult{true,
                       true,
                       sqlite3_column_int(query.value, 2) != 0,
                       static_cast<std::uint64_t>(sqlite3_column_int64(query.value, 1)),
                       static_cast<std::uint32_t>(sqlite3_column_int(query.value, 3)),
                       static_cast<std::uint32_t>(sqlite3_column_int(query.value, 4)),
                       column_text(query.value, 5)};
}
void finish_economy(sqlite3* db, const std::string& token, const std::string& key,
                    const std::string& fingerprint, EconomyResult& result) {
  Statement advance(db, "UPDATE profiles SET version=version+1 WHERE account=?1 "
                        "AND version<9223372036854775807");
  advance.text(db, 1, token);
  advance.step(db);
  if (sqlite3_changes(db) != 1) {
    throw std::runtime_error("Economy profile version exhausted");
  }
  Statement version(db, "SELECT version FROM profiles WHERE account=?1");
  version.text(db, 1, token);
  version.step(db);
  result.version = static_cast<std::uint64_t>(sqlite3_column_int64(version.value, 0));
  Statement record(db,
                   "INSERT INTO economy_operations "
                   "(account,operation_key,fingerprint,version,success,produced,consumed,error) "
                   "VALUES(?1,?2,?3,?4,?5,?6,?7,?8)");
  record.text(db, 1, token);
  record.text(db, 2, key);
  record.text(db, 3, fingerprint);
  record.integer(db, 4, static_cast<std::int64_t>(result.version));
  record.integer(db, 5, result.success);
  record.integer(db, 6, result.produced);
  record.integer(db, 7, result.consumed);
  record.text(db, 8, result.error);
  record.step(db);
  result.committed = true;
}

void record_migration(sqlite3* db, int version, std::string_view sql) {
  Statement insert(db, "INSERT INTO schema_migrations(version,checksum) VALUES(?1,?2)");
  insert.integer(db, 1, version);
  insert.text(db, 2, core::sha256_hex(sql));
  insert.step(db);
}
}  // namespace

Guests::Guests(const std::filesystem::path& path) {
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path());
  }
  try {
    check(sqlite3_open_v2(path.string().c_str(), &db_,
                          SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                          nullptr),
          db_);
    check(sqlite3_busy_timeout(db_, 250), db_);
    int schema;
    {
      Statement version(db_, "PRAGMA user_version");
      version.step(db_);
      schema = sqlite3_column_int(version.value, 0);
    }
    if (schema > 15) {
      throw std::runtime_error("Unsupported guest database schema");
    }
    execute(db_, "PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL; PRAGMA foreign_keys=ON;");
    Transaction migration(db_);
    // A second process may have migrated after our first read while we waited
    // for this write lock. Always make the decision from the locked database.
    {
      Statement version(db_, "PRAGMA user_version");
      version.step(db_);
      schema = sqlite3_column_int(version.value, 0);
    }
    if (schema > 15) {
      throw std::runtime_error("Unsupported guest database schema");
    }
    if (schema < 1) {
      execute(db_, migration_1);
    }
    if (schema < 2) {
      execute(db_, migration_2);
      record_migration(db_, 1, migration_1);
      record_migration(db_, 2, migration_2);
      execute(db_, "PRAGMA user_version=2");
    }
    if (schema < 3) {
      execute(db_, migration_3);
      record_migration(db_, 3, migration_3);
      execute(db_, "PRAGMA user_version=3");
    }
    if (schema < 4) {
      execute(db_, migration_4);
      record_migration(db_, 4, migration_4);
      execute(db_, "PRAGMA user_version=4");
    }
    if (schema < 5) {
      execute(db_, migration_5);
      record_migration(db_, 5, migration_5);
      execute(db_, "PRAGMA user_version=5");
    }
    if (schema < 6) {
      execute(db_, migration_6);
      record_migration(db_, 6, migration_6);
      execute(db_, "PRAGMA user_version=6");
    }
    if (schema < 7) {
      execute(db_, migration_7);
      record_migration(db_, 7, migration_7);
      execute(db_, "PRAGMA user_version=7");
    }
    if (schema < 8) {
      execute(db_, migration_8);
      record_migration(db_, 8, migration_8);
      execute(db_, "PRAGMA user_version=8");
    }
    if (schema < 9) {
      execute(db_, migration_9);
      record_migration(db_, 9, migration_9);
      execute(db_, "PRAGMA user_version=9");
    }
    if (schema < 10) {
      execute(db_, migration_10);
      record_migration(db_, 10, migration_10);
      execute(db_, "PRAGMA user_version=10");
    }
    if (schema < 11) {
      execute(db_, migration_11);
      record_migration(db_, 11, migration_11);
      execute(db_, "PRAGMA user_version=11");
    }
    if (schema < 12) {
      execute(db_, migration_12);
      record_migration(db_, 12, migration_12);
      execute(db_, "PRAGMA user_version=12");
    }
    if (schema < 13) {
      execute(db_, migration_13);
      record_migration(db_, 13, migration_13);
      execute(db_, "PRAGMA user_version=13");
    }
    if (schema < 14) {
      execute(db_, migration_14);
      record_migration(db_, 14, migration_14);
      execute(db_, "PRAGMA user_version=14");
    }
    if (schema < 15) {
      execute(db_, migration_15);
      record_migration(db_, 15, migration_15);
      execute(db_, "PRAGMA user_version=15");
    }
    migration.commit();
  } catch (...) {
    sqlite3_close(db_);
    db_ = nullptr;
    throw;
  }
}
Guests::~Guests() {
  sqlite3_close(db_);
}
Guest Guests::identify(const std::string& token) {
  std::lock_guard lock(mutex_);
  if (bounded_text(token, 128)) {
    bool restored{};
    {
      Statement find(db_, "SELECT token FROM guests WHERE token=?1");
      find.text(db_, 1, token);
      restored = find.step(db_) == SQLITE_ROW;
    }
    if (restored) {
      ensure_starter_locked(token);
      return {token, true};
    }
  }
  Guest guest{random_token(), false};
  Transaction transaction(db_);
  {
    Statement insert(db_, "INSERT INTO guests(token) VALUES(?1)");
    insert.text(db_, 1, guest.token);
    insert.step(db_);
    Statement profile(db_, "INSERT INTO profiles(account) VALUES(?1)");
    profile.text(db_, 1, guest.token);
    profile.step(db_);
  }
  transaction.commit();
  ensure_starter_locked(guest.token);
  return guest;
}

AccountResult Guests::register_account(const std::string& value, const std::string& password) {
  if (!valid_nickname(value)) {
    return {false, {}, {}, "invalid-name"};
  }
  if (!valid_password(password)) {
    return {false, {}, {}, "invalid-password"};
  }
  // Password work must happen outside the shared store lock.
  const auto verifier = hash_password(password);
  std::lock_guard lock(mutex_);
  const auto token = random_token();
  {
    Transaction transaction(db_);
    Statement taken(db_, "SELECT account FROM profiles WHERE name=?1 COLLATE NOCASE");
    taken.text(db_, 1, value);
    if (taken.step(db_) == SQLITE_ROW) {
      return {false, {}, {}, "name-taken"};
    }
    Statement guest(db_, "INSERT INTO guests(token) VALUES(?1)");
    guest.text(db_, 1, token);
    guest.step(db_);
    Statement profile(db_, "INSERT INTO profiles(account,name,version) VALUES(?1,?2,1)");
    profile.text(db_, 1, token);
    profile.text(db_, 2, value);
    profile.step(db_);
    Statement credential(db_, "INSERT INTO account_passwords(account,scheme,salt,digest) "
                              "VALUES(?1,'scrypt/1',?2,?3)");
    credential.text(db_, 1, token);
    credential.text(db_, 2, verifier.salt);
    credential.text(db_, 3, verifier.digest);
    credential.step(db_);
    transaction.commit();
  }
  ensure_starter_locked(token);
  return {true, token, value, {}};
}

AccountResult Guests::account_token(const std::string& value, const std::string& password) const {
  if (!valid_nickname(value) || !valid_password(password)) {
    return {false, {}, {}, "invalid-credentials"};
  }
  AccountResult result;
  // Unknown names take the same password derivation path as registered names.
  PasswordHash verifier{std::string(32, '0'), std::string(64, '0')};
  {
    std::lock_guard lock(mutex_);
    Statement query(db_, "SELECT p.account,p.name,a.salt,a.digest FROM profiles p "
                         "JOIN account_passwords a ON a.account=p.account "
                         "WHERE p.name=?1 COLLATE NOCASE AND a.scheme='scrypt/1'");
    query.text(db_, 1, value);
    if (query.step(db_) == SQLITE_ROW) {
      result.token = column_text(query.value, 0);
      result.name = column_text(query.value, 1);
      verifier = {column_text(query.value, 2), column_text(query.value, 3)};
    }
  }
  if (!verify_password(password, verifier) || result.token.empty()) {
    return {false, {}, {}, "invalid-credentials"};
  }
  result.success = true;
  return result;
}

bool Guests::has_account(const std::string& token) const {
  if (!bounded_text(token, 128)) {
    return false;
  }
  std::lock_guard lock(mutex_);
  Statement query(db_, "SELECT 1 FROM profiles WHERE account=?1");
  query.text(db_, 1, token);
  return query.step(db_) == SQLITE_ROW;
}

bool Guests::has_passkey(const std::string& token) const {
  std::lock_guard lock(mutex_);
  Statement query(db_, "SELECT 1 FROM passkeys WHERE account=?1 LIMIT 1");
  query.text(db_, 1, token);
  return query.step(db_) == SQLITE_ROW;
}

std::optional<Passkey> Guests::passkey(const std::string& credential_id) const {
  std::lock_guard lock(mutex_);
  Statement query(db_, "SELECT account,public_key,user_handle,algorithm,sign_count FROM passkeys "
                       "WHERE credential_id=?1");
  query.text(db_, 1, credential_id);
  if (query.step(db_) != SQLITE_ROW) {
    return std::nullopt;
  }
  return Passkey{credential_id,
                 column_text(query.value, 0),
                 column_text(query.value, 1),
                 column_text(query.value, 2),
                 sqlite3_column_int(query.value, 3),
                 static_cast<std::uint32_t>(sqlite3_column_int64(query.value, 4))};
}

bool Guests::add_passkey(const Passkey& credential) {
  if (!bounded_text(credential.credential_id, 2048) || !bounded_text(credential.public_key, 4096) ||
      !bounded_text(credential.user_handle, 128) ||
      (credential.algorithm != -7 && credential.algorithm != -257) || credential.sign_count != 0) {
    return false;
  }
  std::lock_guard lock(mutex_);
  Transaction transaction(db_);
  Statement limit(db_, "SELECT count(*) FROM passkeys WHERE account=?1");
  limit.text(db_, 1, credential.account);
  limit.step(db_);
  if (sqlite3_column_int(limit.value, 0) >= 10) {
    return false;
  }
  Statement insert(db_,
                   "INSERT INTO passkeys(credential_id,account,public_key,user_handle,algorithm) "
                   "SELECT ?1,?2,?3,?4,?5 WHERE EXISTS(SELECT 1 FROM profiles WHERE account=?2) "
                   "ON CONFLICT(credential_id) DO NOTHING");
  insert.text(db_, 1, credential.credential_id);
  insert.text(db_, 2, credential.account);
  insert.text(db_, 3, credential.public_key);
  insert.text(db_, 4, credential.user_handle);
  insert.integer(db_, 5, credential.algorithm);
  insert.step(db_);
  if (sqlite3_changes(db_) != 1) {
    return false;
  }
  Statement profile(db_, "UPDATE profiles SET version=version+1 WHERE account=?1");
  profile.text(db_, 1, credential.account);
  profile.step(db_);
  transaction.commit();
  return true;
}

bool Guests::advance_passkey_counter(const std::string& credential_id, std::uint32_t previous,
                                     std::uint32_t next) {
  if ((previous != 0 || next != 0) && next <= previous) {
    return false;
  }
  std::lock_guard lock(mutex_);
  Statement update(db_,
                   "UPDATE passkeys SET sign_count=?1 WHERE credential_id=?2 AND sign_count=?3");
  update.integer(db_, 1, next);
  update.text(db_, 2, credential_id);
  update.integer(db_, 3, previous);
  update.step(db_);
  return sqlite3_changes(db_) == 1;
}

bool Guests::ensure_starter(const std::string& token) {
  std::lock_guard lock(mutex_);
  return ensure_starter_locked(token);
}

bool Guests::ensure_starter_locked(const std::string& token) {
  Transaction transaction(db_);
  std::int64_t version{};
  {
    Statement profile(db_, "SELECT starter_granted,version FROM profiles WHERE account=?1");
    profile.text(db_, 1, token);
    if (profile.step(db_) != SQLITE_ROW) {
      return false;
    }
    if (sqlite3_column_int(profile.value, 0)) {
      transaction.commit();
      return true;
    }
    version = sqlite3_column_int64(profile.value, 1);
  }
  if (version == std::numeric_limits<std::int64_t>::max()) {
    throw std::overflow_error("Starter profile version overflow");
  }
  // Petal IDs follow the frozen current client registry: Basic=1, Rose=5.
  for (const auto& [type, quantity] : {std::pair{1, 5}}) {
    std::int64_t current{};
    {
      Statement select(db_,
                       "SELECT count FROM inventory WHERE account=?1 AND type=?2 AND rarity=0");
      select.text(db_, 1, token);
      select.integer(db_, 2, type);
      if (select.step(db_) == SQLITE_ROW) {
        current = sqlite3_column_int64(select.value, 0);
      }
    }
    if (current > std::numeric_limits<std::int64_t>::max() - quantity) {
      throw std::overflow_error("Starter inventory overflow");
    }
    Statement insert(db_, "INSERT INTO inventory(account,type,rarity,count) VALUES(?1,?2,0,?3) "
                          "ON CONFLICT(account,type,rarity) DO UPDATE SET count=excluded.count");
    insert.text(db_, 1, token);
    insert.integer(db_, 2, type);
    insert.integer(db_, 3, current + quantity);
    insert.step(db_);
  }
  // starter gift: 5 Common Basic + 1 Super Mimic in slot 1
  {
    Statement gift(db_, "INSERT INTO inventory(account,type,rarity,count) VALUES(?1,93,7,1) "
                        "ON CONFLICT(account,type,rarity) DO UPDATE SET count=max(count,1)");
    gift.text(db_, 1, token);
    gift.step(db_);
    Statement soul(db_, "INSERT INTO equipment(account,slot,type,rarity) VALUES(?1,0,93,7) "
                        "ON CONFLICT(account,slot) DO UPDATE SET type=93, rarity=7");
    soul.text(db_, 1, token);
    soul.step(db_);
  }
  for (int slot = 1; slot < 5; ++slot) {
    Statement equip(db_, "INSERT INTO equipment(account,slot,type,rarity) VALUES(?1,?2,1,0)");
    equip.text(db_, 1, token);
    equip.integer(db_, 2, slot);
    equip.step(db_);
  }
  Statement update(db_, "UPDATE profiles SET starter_granted=1,version=version+1 WHERE account=?1");
  update.text(db_, 1, token);
  update.step(db_);
  transaction.commit();
  return true;
}

std::vector<EquipmentEntry> Guests::equipment(const std::string& token) const {
  std::lock_guard lock(mutex_);
  return read_equipment(db_, token);
}

core::TalentSet Guests::talents(const std::string& token) const {
  std::lock_guard lock(mutex_);
  return read_talents(db_, token);
}

EconomyResult Guests::change_talents(const std::string& token, const std::string& key,
                                    std::optional<std::uint32_t> talent, bool unlock) {
  if (!bounded_text(key, 256) || (talent && !core::talent_definition(*talent))) {
    return {false, false, false, 0, 0, 0, "invalid-talent"};
  }
  const auto fingerprint = talent ? "talent/1:" + std::to_string(*talent) +
                                       (unlock ? ":unlock" : ":refund")
                                 : "talent/1:reset";
  std::lock_guard lock(mutex_);
  Transaction transaction(db_);
  if (const auto replay = replay_economy(db_, token, key, fingerprint)) {
    return *replay;
  }
  auto after = read_talents(db_, token);
  const auto old_slots = core::talent_effects(after).slots;
  Statement profile(db_, "SELECT experience FROM profiles WHERE account=?1");
  profile.text(db_, 1, token);
  if (profile.step(db_) != SQLITE_ROW) {
    return {false, false, false, 0, 0, 0, "unknown-account"};
  }
  if (!talent) {
    after.clear();
  } else if (unlock) {
    const auto* definition = core::talent_definition(*talent);
    for (const auto dependency : definition->deps) {
      if (!after.contains(dependency)) {
        return {false, false, false, 0, 0, 0, "talent-prerequisite"};
      }
    }
    after.insert(*talent);
    std::uint32_t spent{};
    for (const auto id : after) {
      spent += core::talent_definition(id)->cost;
    }
    const auto level = core::level_from_experience(sqlite3_column_int64(profile.value, 0));
    const auto earned = level - 1 + level / 5 + 8 * (level / 10);
    if (spent > earned) {
      return {false, false, false, 0, 0, 0, "insufficient-talent-points"};
    }
  } else {
    after.erase(*talent);
    bool removed;
    do {
      removed = false;
      for (const auto& definition : core::talent_definitions()) {
        if (after.contains(definition.id) &&
            std::any_of(definition.deps.begin(), definition.deps.end(),
                        [&](auto dependency) { return !after.contains(dependency); })) {
          after.erase(definition.id);
          removed = true;
        }
      }
    } while (removed);
  }
  Statement remove(db_, "DELETE FROM talents WHERE account=?1");
  remove.text(db_, 1, token);
  remove.step(db_);
  for (const auto id : after) {
    Statement insert(db_, "INSERT INTO talents(account,id) VALUES(?1,?2)");
    insert.text(db_, 1, token);
    insert.integer(db_, 2, id);
    insert.step(db_);
  }
  const auto new_slots = core::talent_effects(after).slots;
  if (new_slots != old_slots) {
    const auto equipped = read_equipment(db_, token);
    Statement clear(db_, "DELETE FROM equipment WHERE account=?1");
    clear.text(db_, 1, token);
    clear.step(db_);
    for (const auto& item : equipped) {
      const bool reserve = item.slot >= old_slots;
      const auto index = reserve ? item.slot - old_slots : item.slot;
      if (index >= new_slots) continue;
      Statement insert(db_, "INSERT INTO equipment(account,slot,type,rarity) VALUES(?1,?2,?3,?4)");
      insert.text(db_, 1, token);
      insert.integer(db_, 2, index + (reserve ? new_slots : 0));
      insert.integer(db_, 3, item.type);
      insert.integer(db_, 4, item.rarity);
      insert.step(db_);
    }
  }
  EconomyResult result;
  result.success = true;
  finish_economy(db_, token, key, fingerprint, result);
  transaction.commit();
  return result;
}

EconomyResult Guests::change_equipment(const std::string& token, const std::string& key,
                                       std::uint32_t operation,
                                       const std::vector<EquipmentEntry>& items,
                                       std::optional<std::uint32_t> loadout_index) {
  if (!bounded_text(key, 256) || items.empty() || items.size() > 20 ||
      (loadout_index &&
       (operation != equipment_operation::select_loadout || *loadout_index >= 20))) {
    return {false, false, false, 0, 0, 0, "invalid-equipment"};
  }
  std::string fingerprint = "equipment/1:" + std::to_string(operation);
  if (loadout_index) {
    fingerprint += ":loadout=" + std::to_string(*loadout_index);
  }
  for (const auto& item : items) {
    if (item.slot >= 20 || item.type > 118 || item.rarity < 0 || item.rarity > 9) {
      return {false, false, false, 0, 0, 0, "invalid-equipment"};
    }
    fingerprint += ":" + std::to_string(item.slot) + "," + std::to_string(item.type) + "," +
                   std::to_string(item.rarity);
  }
  std::lock_guard lock(mutex_);
  Transaction transaction(db_);
  if (const auto replay = replay_economy(db_, token, key, fingerprint)) {
    return *replay;
  }
  const auto slots = core::talent_effects(read_talents(db_, token)).slots;
  for (const auto& item : items) {
    if (item.slot >= 2 * slots) {
      return {false, false, false, 0, 0, 0, "invalid-equipment"};
    }
  }
  auto before = read_equipment(db_, token);
  std::map<std::uint32_t, EquipmentEntry> after;
  for (const auto& item : before) {
    after[item.slot] = item;
  }
  const auto matches = [&](const EquipmentEntry& expected) {
    const auto found = after.find(expected.slot);
    return found == after.end() ? expected.type == 0 : found->second == expected;
  };
  const auto set = [&](const EquipmentEntry& item) {
    if (item.type) {
      after[item.slot] = item;
    } else {
      after.erase(item.slot);
    }
  };
  if ((operation == equipment_operation::equip_from_inventory ||
       operation == equipment_operation::assign_secondary) &&
      items.size() == 1) {
    set(items[0]);
  } else if (operation == equipment_operation::unequip_to_inventory && items.size() == 1 &&
             matches(items[0])) {
    after.erase(items[0].slot);
  } else if (operation == equipment_operation::swap && items.size() == 2 &&
             items[0].slot != items[1].slot && matches(items[0]) && matches(items[1])) {
    set({items[0].slot, items[1].type, items[1].rarity});
    set({items[1].slot, items[0].type, items[0].rarity});
  } else if (operation == equipment_operation::select_loadout) {
    after.clear();
    for (const auto& item : items) {
      set(item);
    }
  } else {
    return {false, false, false, 0, 0, 0, "stale-equipment"};
  }
  std::map<std::pair<std::uint32_t, int>, std::int64_t> used;
  for (const auto& [slot, item] : after) {
    if (++used[{item.type, item.rarity}] > owned(db_, token, item.type, item.rarity)) {
      return {false, false, false, 0, 0, 0, "item-not-available"};
    }
  }
  Statement remove(db_, "DELETE FROM equipment WHERE account=?1");
  remove.text(db_, 1, token);
  remove.step(db_);
  for (const auto& [slot, item] : after) {
    Statement insert(db_, "INSERT INTO equipment(account,slot,type,rarity) VALUES(?1,?2,?3,?4)");
    insert.text(db_, 1, token);
    insert.integer(db_, 2, slot);
    insert.integer(db_, 3, item.type);
    insert.integer(db_, 4, item.rarity);
    insert.step(db_);
  }
  if (loadout_index) {
    Statement select(db_, "INSERT INTO player_settings(account,selected_loadout) VALUES(?1,?2) "
                          "ON CONFLICT(account) DO UPDATE SET selected_loadout=excluded.selected_loadout");
    select.text(db_, 1, token);
    select.integer(db_, 2, *loadout_index);
    select.step(db_);
  }
  EconomyResult result;
  result.success = true;
  finish_economy(db_, token, key, fingerprint, result);
  transaction.commit();
  return result;
}

PlayerSettings Guests::settings(const std::string& token) const {
  std::lock_guard lock(mutex_);
  PlayerSettings result;
  Statement settings(db_, "SELECT auto_save,selected_loadout,auto_activate_bonus "
                          "FROM player_settings WHERE account=?1");
  settings.text(db_, 1, token);
  if (settings.step(db_) == SQLITE_ROW) {
    result.auto_save = sqlite3_column_int(settings.value, 0) != 0;
    if (sqlite3_column_type(settings.value, 1) != SQLITE_NULL) {
      result.selected_loadout = static_cast<std::uint32_t>(sqlite3_column_int(settings.value, 1));
    }
    result.auto_activate_bonus = sqlite3_column_int(settings.value, 2) != 0;
  }
  Statement loadouts(db_, "SELECT loadout_index,zoom FROM saved_loadouts "
                          "WHERE account=?1 ORDER BY loadout_index");
  loadouts.text(db_, 1, token);
  while (loadouts.step(db_) == SQLITE_ROW) {
    SavedLoadout loadout;
    loadout.index = static_cast<std::uint32_t>(sqlite3_column_int(loadouts.value, 0));
    loadout.zoom = static_cast<float>(sqlite3_column_double(loadouts.value, 1));
    Statement items(db_, "SELECT slot,type,rarity FROM saved_loadout_equipment "
                        "WHERE account=?1 AND loadout_index=?2 ORDER BY slot");
    items.text(db_, 1, token);
    items.integer(db_, 2, loadout.index);
    while (items.step(db_) == SQLITE_ROW) {
      loadout.equipment.push_back({static_cast<std::uint32_t>(sqlite3_column_int(items.value, 0)),
                                   static_cast<std::uint32_t>(sqlite3_column_int(items.value, 1)),
                                   sqlite3_column_int(items.value, 2)});
    }
    result.loadouts.push_back(std::move(loadout));
  }
  return result;
}

bool Bonus::available(double now) const {
  return std::isfinite(now) && now >= 0 && (!activated_at || now >= *activated_at + cooldown);
}

std::uint32_t Bonus::multiplier(double now) const {
  if (!activated_at || !std::isfinite(now) || now < *activated_at ||
      now >= *activated_at + duration) {
    return 1;
  }
  return streak != 0 && streak % 7 == 0 ? 3 : 2;
}

Bonus Guests::bonus(const std::string& token) const {
  std::lock_guard lock(mutex_);
  return read_bonus(db_, token);
}

EconomyResult Guests::activate_bonus(const std::string& token, const std::string& key, double now) {
  if (!bounded_text(key, 256) || !std::isfinite(now) || now < 0) {
    return {false, false, false, 0, 0, 0, "invalid-bonus"};
  }
  std::lock_guard lock(mutex_);
  Transaction transaction(db_);
  constexpr auto fingerprint = "activate-bonus/1";
  if (const auto replay = replay_economy(db_, token, key, fingerprint)) {
    return *replay;
  }
  Statement profile(db_, "SELECT 1 FROM profiles WHERE account=?1");
  profile.text(db_, 1, token);
  if (profile.step(db_) != SQLITE_ROW) {
    return {false, false, false, 0, 0, 0, "unknown-account"};
  }
  const auto previous = read_bonus(db_, token);
  EconomyResult result;
  result.success = previous.available(now);
  if (result.success) {
    const auto streak = previous.activated_at && now < *previous.activated_at + Bonus::streak_expiry
                            ? previous.streak % 7 + 1
                            : 1;
    Statement update(db_, "INSERT INTO account_bonus(account,activated_at,streak) VALUES(?1,?2,?3) "
                          "ON CONFLICT(account) DO UPDATE SET activated_at=excluded.activated_at,"
                          "streak=excluded.streak");
    update.text(db_, 1, token);
    update.real(db_, 2, now);
    update.integer(db_, 3, streak);
    update.step(db_);
  } else {
    result.error = "bonus-unavailable";
  }
  // Rejected activations are durable too: retrying that request after the
  // cooldown must not turn it into a new activation.
  finish_economy(db_, token, key, fingerprint, result);
  transaction.commit();
  return result;
}

SocialSettings Guests::social_settings(const std::string& token) const {
  std::lock_guard lock(mutex_);
  SocialSettings result;
  Statement query(db_, "SELECT auto_join_squads,receive_squad_invites,local_chat,whispers,"
                       "squad_chat,guild_chat FROM social_settings WHERE account=?1");
  query.text(db_, 1, token);
  if (query.step(db_) == SQLITE_ROW) {
    result.auto_join_squads = sqlite3_column_int(query.value, 0) != 0;
    result.receive_squad_invites = sqlite3_column_int(query.value, 1) != 0;
    result.local_chat = sqlite3_column_int(query.value, 2) != 0;
    result.whispers = sqlite3_column_int(query.value, 3) != 0;
    result.squad_chat = sqlite3_column_int(query.value, 4) != 0;
    result.guild_chat = sqlite3_column_int(query.value, 5) != 0;
  }
  return result;
}

bool Guests::save_social_settings(const std::string& token, const SocialSettings& settings) {
  std::lock_guard lock(mutex_);
  Transaction transaction(db_);
  Statement profile(db_, "SELECT 1 FROM profiles WHERE account=?1");
  profile.text(db_, 1, token);
  if (profile.step(db_) != SQLITE_ROW) return false;
  Statement update(db_, "INSERT INTO social_settings(account,auto_join_squads,receive_squad_invites,"
                        "local_chat,whispers,squad_chat,guild_chat) VALUES(?1,?2,?3,?4,?5,?6,?7) "
                        "ON CONFLICT(account) DO UPDATE SET "
                        "auto_join_squads=excluded.auto_join_squads,"
                        "receive_squad_invites=excluded.receive_squad_invites,"
                        "local_chat=excluded.local_chat,whispers=excluded.whispers,"
                        "squad_chat=excluded.squad_chat,guild_chat=excluded.guild_chat");
  update.text(db_, 1, token);
  update.integer(db_, 2, settings.auto_join_squads);
  update.integer(db_, 3, settings.receive_squad_invites);
  update.integer(db_, 4, settings.local_chat);
  update.integer(db_, 5, settings.whispers);
  update.integer(db_, 6, settings.squad_chat);
  update.integer(db_, 7, settings.guild_chat);
  update.step(db_);
  transaction.commit();
  return true;
}

EconomyResult Guests::save_settings(const std::string& token, const std::string& key,
                                    const std::vector<SavedLoadout>& loadouts,
                                    std::optional<bool> auto_save,
                                    std::optional<bool> auto_activate_bonus) {
  if (!bounded_text(key, 256) || loadouts.size() > 20 ||
      (loadouts.empty() && !auto_save && !auto_activate_bonus)) {
    return {false, false, false, 0, 0, 0, "invalid-settings"};
  }
  auto normalized = loadouts;
  std::sort(normalized.begin(), normalized.end(),
            [](const auto& left, const auto& right) { return left.index < right.index; });
  std::string fingerprint = "settings/1:auto=" +
                            (auto_save ? std::to_string(*auto_save) : std::string("unchanged"));
  if (auto_activate_bonus) {
    fingerprint += ":bonus=" + std::to_string(*auto_activate_bonus);
  }
  std::optional<std::uint32_t> previous;
  for (auto& loadout : normalized) {
    if (loadout.index >= 20 || previous == loadout.index || !std::isfinite(loadout.zoom) ||
        loadout.zoom < 0 || loadout.equipment.size() > 20) {
      return {false, false, false, 0, 0, 0, "invalid-settings"};
    }
    previous = loadout.index;
    std::sort(loadout.equipment.begin(), loadout.equipment.end(),
              [](const auto& left, const auto& right) { return left.slot < right.slot; });
    std::optional<std::uint32_t> previous_slot;
    for (const auto& item : loadout.equipment) {
      if (item.slot >= 20 || previous_slot == item.slot || item.type > 118 || item.rarity < 0 ||
          item.rarity > 9) {
        return {false, false, false, 0, 0, 0, "invalid-settings"};
      }
      previous_slot = item.slot;
    }
    std::erase_if(loadout.equipment, [](const auto& item) { return item.type == 0; });
    fingerprint += ":" + std::to_string(loadout.index) + "," +
                   std::to_string(std::bit_cast<std::uint32_t>(loadout.zoom));
    for (const auto& item : loadout.equipment) {
      fingerprint += ":" + std::to_string(item.slot) + "," + std::to_string(item.type) + "," +
                     std::to_string(item.rarity);
    }
  }
  std::lock_guard lock(mutex_);
  Transaction transaction(db_);
  if (const auto replay = replay_economy(db_, token, key, fingerprint)) {
    return *replay;
  }
  Statement profile(db_, "SELECT 1 FROM profiles WHERE account=?1");
  profile.text(db_, 1, token);
  if (profile.step(db_) != SQLITE_ROW) {
    return {false, false, false, 0, 0, 0, "unknown-account"};
  }
  if (auto_save) {
    Statement update(db_, "INSERT INTO player_settings(account,auto_save) VALUES(?1,?2) "
                          "ON CONFLICT(account) DO UPDATE SET auto_save=excluded.auto_save");
    update.text(db_, 1, token);
    update.integer(db_, 2, *auto_save);
    update.step(db_);
  }
  if (auto_activate_bonus) {
    Statement update(db_, "INSERT INTO player_settings(account,auto_activate_bonus) VALUES(?1,?2) "
                          "ON CONFLICT(account) DO UPDATE SET "
                          "auto_activate_bonus=excluded.auto_activate_bonus");
    update.text(db_, 1, token);
    update.integer(db_, 2, *auto_activate_bonus);
    update.step(db_);
  }
  for (const auto& loadout : normalized) {
    Statement header(db_, "INSERT INTO saved_loadouts(account,loadout_index,zoom) VALUES(?1,?2,?3) "
                          "ON CONFLICT(account,loadout_index) DO UPDATE SET zoom=excluded.zoom");
    header.text(db_, 1, token);
    header.integer(db_, 2, loadout.index);
    header.real(db_, 3, loadout.zoom);
    header.step(db_);
    Statement clear(db_, "DELETE FROM saved_loadout_equipment WHERE account=?1 AND loadout_index=?2");
    clear.text(db_, 1, token);
    clear.integer(db_, 2, loadout.index);
    clear.step(db_);
    for (const auto& item : loadout.equipment) {
      Statement insert(db_, "INSERT INTO saved_loadout_equipment(account,loadout_index,slot,type,rarity) "
                            "VALUES(?1,?2,?3,?4,?5)");
      insert.text(db_, 1, token);
      insert.integer(db_, 2, loadout.index);
      insert.integer(db_, 3, item.slot);
      insert.integer(db_, 4, item.type);
      insert.integer(db_, 5, item.rarity);
      insert.step(db_);
    }
  }
  EconomyResult result;
  result.success = true;
  finish_economy(db_, token, key, fingerprint, result);
  transaction.commit();
  return result;
}

EconomyResult Guests::craft(const std::string& token, const std::string& key, std::uint32_t type,
                            int rarity, std::uint32_t selected, std::uint32_t observed_count,
                            const std::function<CraftRoll()>& next_roll) {
  // LOCAL-CHOICE: five-material attempts, 64% / 2^rarity chance, 1..4 loss.
  // Official server pity/boost rules remain unknown; this never consumes equipment.
  if (!bounded_text(key, 256) || type == 0 || type > 118 || rarity < 0 || rarity > 7 ||
      (type == 1 && rarity == 0) || selected < 5 || !next_roll) {
    return {false, false, false, 0, 0, 0, "invalid-craft"};
  }
  const auto fingerprint = "craft/1:" + std::to_string(type) + ":" + std::to_string(rarity) + ":" +
                           std::to_string(selected) + ":" + std::to_string(observed_count);
  std::lock_guard lock(mutex_);
  Transaction transaction(db_);
  if (const auto replay = replay_economy(db_, token, key, fingerprint)) {
    return *replay;
  }
  const auto count = owned(db_, token, type, rarity);
  std::int64_t equipped{};
  for (const auto& item : read_equipment(db_, token)) {
    if (item.type == type && item.rarity == rarity) {
      ++equipped;
    }
  }
  if (count - equipped < selected) {
    return {false, false, false, 0, 0, 0, "insufficient-materials"};
  }
  EconomyResult result;
  const auto target = owned(db_, token, type, rarity + 1);
  // Craft-All command 7 selects any count, including nonmultiples of five.
  // Reuse failed attempts' survivors until fewer than five selected copies remain;
  // command 34 reports the aggregate output and loss (e.g. 36 -> 2 outputs, 35 loss).
  // Each attempt draws independently, after the durable replay and ownership checks.
  const auto chance = std::ldexp(0.64, -rarity);
  while (selected - result.consumed >= 5) {
    const auto roll = next_roll();
    if (!std::isfinite(roll.value) || roll.value < 0 || roll.value >= 1 || roll.failure_loss < 1 ||
        roll.failure_loss > 4) {
      return {false, false, false, 0, 0, 0, "invalid-craft"};
    }
    if (roll.value < chance) {
      ++result.produced;
      result.consumed += 5;
      if (static_cast<std::uint64_t>(target) + result.produced >
          std::numeric_limits<std::uint32_t>::max()) {
        return {false, false, false, 0, 0, 0, "inventory-overflow"};
      }
    } else {
      result.consumed += roll.failure_loss;
    }
  }
  result.success = result.produced != 0;
  Statement consume(db_, "UPDATE inventory SET count=count-?4 "
                         "WHERE account=?1 AND type=?2 AND rarity=?3");
  consume.text(db_, 1, token);
  consume.integer(db_, 2, type);
  consume.integer(db_, 3, rarity);
  consume.integer(db_, 4, result.consumed);
  consume.step(db_);
  if (result.produced) {
    Statement produce(db_,
                      "INSERT INTO inventory(account,type,rarity,count) VALUES(?1,?2,?3,?4) "
                      "ON CONFLICT(account,type,rarity) DO UPDATE SET count=count+excluded.count");
    produce.text(db_, 1, token);
    produce.integer(db_, 2, type);
    produce.integer(db_, 3, rarity + 1);
    produce.integer(db_, 4, result.produced);
    produce.step(db_);
  }
  finish_economy(db_, token, key, fingerprint, result);
  transaction.commit();
  return result;
}

PickupResult Guests::pickup(const std::string& token, const std::string& drop_key,
                            std::uint32_t type, int rarity, std::int64_t count,
                            const std::string& rules_version) {
  std::lock_guard lock(mutex_);
  if (!bounded_text(token, 128) || !bounded_text(drop_key, 256) ||
      !bounded_text(rules_version, 128) || type == 0 || type > 65535 || rarity < 0 || rarity > 9 ||
      count <= 0) {
    return {false, false, 0, 0, "invalid-pickup"};
  }
  const auto fingerprint = core::sha256_hex(
      std::to_string(type) + "/" + std::to_string(rarity) + "/" + std::to_string(count) + "/" +
      std::to_string(rules_version.size()) + ":" + rules_version);
  Transaction transaction(db_);
  {
    Statement operation(
        db_, "SELECT account,fingerprint,profile_version,balance_after FROM pickup_operations "
             "WHERE drop_key=?1");
    operation.text(db_, 1, drop_key);
    if (operation.step(db_) == SQLITE_ROW) {
      if (column_text(operation.value, 0) != token) {
        return {false, false, 0, 0, "drop-already-claimed"};
      }
      if (column_text(operation.value, 1) != fingerprint) {
        return {false, false, 0, 0, "operation-conflict"};
      }
      return {true,
              true,
              static_cast<std::uint64_t>(sqlite3_column_int64(operation.value, 2)),
              sqlite3_column_int64(operation.value, 3),
              {}};
    }
  }
  std::int64_t version;
  {
    Statement profile(db_, "SELECT version FROM profiles WHERE account=?1");
    profile.text(db_, 1, token);
    if (profile.step(db_) != SQLITE_ROW) {
      return {false, false, 0, 0, "unknown-account"};
    }
    version = sqlite3_column_int64(profile.value, 0);
  }
  std::int64_t current = 0;
  {
    Statement balance(db_,
                      "SELECT count FROM inventory WHERE account=?1 AND type=?2 AND rarity=?3");
    balance.text(db_, 1, token);
    balance.integer(db_, 2, type);
    balance.integer(db_, 3, rarity);
    if (balance.step(db_) == SQLITE_ROW) {
      current = sqlite3_column_int64(balance.value, 0);
    }
  }
  constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
  if (version == maximum || current > maximum - count) {
    return {false, false, 0, 0, "integer-overflow"};
  }
  ++version;
  const auto after = current + count;
  {
    Statement balance(db_, "INSERT INTO inventory(account,type,rarity,count) VALUES(?1,?2,?3,?4) "
                           "ON CONFLICT(account,type,rarity) DO UPDATE SET count=excluded.count");
    balance.text(db_, 1, token);
    balance.integer(db_, 2, type);
    balance.integer(db_, 3, rarity);
    balance.integer(db_, 4, after);
    balance.step(db_);
    Statement profile(db_, "UPDATE profiles SET version=?1 WHERE account=?2");
    profile.integer(db_, 1, version);
    profile.text(db_, 2, token);
    profile.step(db_);
    Statement operation(
        db_, "INSERT INTO pickup_operations(drop_key,account,fingerprint,rules_version,type,rarity,"
             "quantity,profile_version,balance_after) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9)");
    operation.text(db_, 1, drop_key);
    operation.text(db_, 2, token);
    operation.text(db_, 3, fingerprint);
    operation.text(db_, 4, rules_version);
    operation.integer(db_, 5, type);
    operation.integer(db_, 6, rarity);
    operation.integer(db_, 7, count);
    operation.integer(db_, 8, version);
    operation.integer(db_, 9, after);
    operation.step(db_);
    Statement outbox(db_, "INSERT INTO pickup_outbox(operation_id) VALUES(last_insert_rowid())");
    outbox.step(db_);
  }
  transaction.commit();
  return {true, false, static_cast<std::uint64_t>(version), after, {}};
}

std::vector<InventoryEntry> Guests::inventory(const std::string& token) const {
  std::lock_guard lock(mutex_);
  Statement select(db_,
                   "SELECT type,rarity,count FROM inventory WHERE account=?1 ORDER BY type,rarity");
  select.text(db_, 1, token);
  std::vector<InventoryEntry> result;
  while (select.step(db_) == SQLITE_ROW) {
    result.push_back({static_cast<std::uint32_t>(sqlite3_column_int64(select.value, 0)),
                      sqlite3_column_int(select.value, 1), sqlite3_column_int64(select.value, 2)});
  }
  return result;
}

void Guests::record_mob_defeat(const std::string& token, const std::string& key, std::uint32_t type,
                               std::uint8_t rarity, std::uint32_t experience) {
  std::lock_guard lock(mutex_);
  Transaction transaction(db_);
  Statement receipt(db_, "INSERT INTO mob_defeat_events(key,account) VALUES(?1,?2) "
                         "ON CONFLICT(key) DO NOTHING");
  receipt.text(db_, 1, key);
  receipt.text(db_, 2, token);
  receipt.step(db_);
  if (sqlite3_changes(db_) == 0) {
    transaction.commit();
    return;
  }
  Statement count(db_, "INSERT INTO mob_defeats(account,type,rarity,count) VALUES(?1,?2,?3,1) "
                       "ON CONFLICT(account,type,rarity) DO UPDATE SET count=count+1 "
                       "WHERE count<4294967295");
  count.text(db_, 1, token);
  count.integer(db_, 2, type);
  count.integer(db_, 3, rarity);
  count.step(db_);
  if (sqlite3_changes(db_) != 0 || experience != 0) {
    Statement advance(db_, "UPDATE profiles SET version=version+1, "
                           "experience=MIN(experience,?3)+?2 WHERE account=?1 "
                           "AND version<9223372036854775807");
    advance.text(db_, 1, token);
    advance.integer(db_, 2, experience);
    advance.integer(db_, 3, maximum_experience - experience);
    advance.step(db_);
    if (sqlite3_changes(db_) != 1) {
      throw std::runtime_error("Mob defeat profile version exhausted");
    }
  }
  transaction.commit();
}

std::vector<MobDefeatCount> Guests::mob_defeats(const std::string& token) const {
  std::lock_guard lock(mutex_);
  Statement select(db_, "SELECT type,rarity,count FROM mob_defeats WHERE account=?1 "
                        "ORDER BY type,rarity");
  select.text(db_, 1, token);
  std::vector<MobDefeatCount> result;
  while (select.step(db_) == SQLITE_ROW) {
    result.push_back({static_cast<std::uint32_t>(sqlite3_column_int(select.value, 0)),
                      static_cast<std::uint8_t>(sqlite3_column_int(select.value, 1)),
                      static_cast<std::uint32_t>(sqlite3_column_int64(select.value, 2))});
  }
  return result;
}

std::int64_t Guests::experience(const std::string& token) const {
  std::lock_guard lock(mutex_);
  Statement select(db_, "SELECT experience FROM profiles WHERE account=?1");
  select.text(db_, 1, token);
  return select.step(db_) == SQLITE_ROW ? sqlite3_column_int64(select.value, 0) : 0;
}

std::string Guests::name(const std::string& token) const {
  std::lock_guard lock(mutex_);
  Statement select(db_, "SELECT name FROM profiles WHERE account=?1");
  select.text(db_, 1, token);
  return select.step(db_) == SQLITE_ROW ? column_text(select.value, 0) : std::string{};
}

NameResult Guests::set_name(const std::string& token, const std::string& value) {
  if (!bounded_text(token, 128) || !valid_nickname(value)) {
    return {false, false, 0, {}, "invalid-name"};
  }
  std::lock_guard lock(mutex_);
  Transaction transaction(db_);
  std::string current;
  std::int64_t version{};
  {
    Statement profile(db_, "SELECT name,version FROM profiles WHERE account=?1");
    profile.text(db_, 1, token);
    if (profile.step(db_) != SQLITE_ROW) {
      return {false, false, 0, {}, "unknown-account"};
    }
    current = column_text(profile.value, 0);
    version = sqlite3_column_int64(profile.value, 1);
  }
  if (current == value) {
    transaction.commit();
    return {true, true, static_cast<std::uint64_t>(version), current, {}};
  }
  if (!current.empty()) {
    return {false, false, 0, current, "name-permanent"};
  }
  {
    Statement taken(db_,
                    "SELECT account FROM profiles WHERE name=?1 COLLATE NOCASE AND account<>?2");
    taken.text(db_, 1, value);
    taken.text(db_, 2, token);
    if (taken.step(db_) == SQLITE_ROW) {
      return {false, false, 0, {}, "name-taken"};
    }
  }
  if (version == std::numeric_limits<std::int64_t>::max()) {
    return {false, false, 0, {}, "profile-version-exhausted"};
  }
  {
    // Only an unset name can be committed; a concurrent writer's value is
    // preserved instead of overwritten.
    Statement update(db_, "UPDATE profiles SET name=?1,version=version+1 "
                          "WHERE account=?2 AND name IS NULL");
    update.text(db_, 1, value);
    update.text(db_, 2, token);
    update.step(db_);
    if (sqlite3_changes(db_) != 1) {
      return {false, false, 0, {}, "name-permanent"};
    }
  }
  {
    Statement read(db_, "SELECT version FROM profiles WHERE account=?1");
    read.text(db_, 1, token);
    read.step(db_);
    version = sqlite3_column_int64(read.value, 0);
  }
  transaction.commit();
  return {true, false, static_cast<std::uint64_t>(version), value, {}};
}

std::uint64_t Guests::profile_version(const std::string& token) const {
  std::lock_guard lock(mutex_);
  Statement select(db_, "SELECT version FROM profiles WHERE account=?1");
  select.text(db_, 1, token);
  return select.step(db_) == SQLITE_ROW
             ? static_cast<std::uint64_t>(sqlite3_column_int64(select.value, 0))
             : 0;
}

std::uint64_t Guests::pickup_count() const {
  std::lock_guard lock(mutex_);
  Statement select(db_, "SELECT count(*) FROM pickup_operations");
  select.step(db_);
  return static_cast<std::uint64_t>(sqlite3_column_int64(select.value, 0));
}

std::vector<PickupOutbox> Guests::pending_pickups(const std::string& token,
                                                  std::size_t limit) const {
  std::lock_guard lock(mutex_);
  Statement select(db_, "SELECT p.drop_key,p.type,p.rarity,p.quantity,p.profile_version "
                        "FROM pickup_operations p JOIN pickup_outbox o ON p.id=o.operation_id "
                        "WHERE p.account=?1 AND o.delivered=0 ORDER BY p.id LIMIT ?2");
  select.text(db_, 1, token);
  select.integer(db_, 2, static_cast<std::int64_t>(std::min<std::size_t>(limit, 1024)));
  std::vector<PickupOutbox> result;
  while (select.step(db_) == SQLITE_ROW) {
    result.push_back({column_text(select.value, 0),
                      static_cast<std::uint32_t>(sqlite3_column_int64(select.value, 1)),
                      sqlite3_column_int(select.value, 2), sqlite3_column_int64(select.value, 3),
                      static_cast<std::uint64_t>(sqlite3_column_int64(select.value, 4))});
  }
  return result;
}

void Guests::acknowledge_pickup(const std::string& token, const std::string& drop_key) {
  std::lock_guard lock(mutex_);
  Statement update(db_, "UPDATE pickup_outbox SET delivered=1 WHERE operation_id IN("
                        "SELECT id FROM pickup_operations WHERE account=?1 AND drop_key=?2)");
  update.text(db_, 1, token);
  update.text(db_, 2, drop_key);
  update.step(db_);
}

std::optional<WorldProgress> Guests::world_progress(const std::string& token) const {
  std::lock_guard lock(mutex_);
  Statement query(
      db_, "SELECT map_id,checkpoint_map,checkpoint_id,tier,last_touched,death_count,eligible "
           "FROM world_progress WHERE account=?1");
  query.text(db_, 1, token);
  if (query.step(db_) != SQLITE_ROW) {
    return std::nullopt;
  }
  return WorldProgress{column_text(query.value, 0),
                       column_text(query.value, 1),
                       column_text(query.value, 2),
                       sqlite3_column_int(query.value, 3),
                       static_cast<std::uint64_t>(sqlite3_column_int64(query.value, 4)),
                       static_cast<std::uint64_t>(sqlite3_column_int64(query.value, 5)),
                       sqlite3_column_int(query.value, 6) != 0};
}
std::vector<std::string> Guests::visited_maps(const std::string& token) const {
  std::lock_guard lock(mutex_);
  Statement query(db_, "SELECT map_id FROM visited_maps WHERE account=?1 ORDER BY map_id");
  query.text(db_, 1, token);
  std::vector<std::string> result;
  while (query.step(db_) == SQLITE_ROW) {
    result.push_back(column_text(query.value, 0));
  }
  return result;
}
void Guests::save_world_progress(const std::string& token, const WorldProgress& progress) {
  if (!bounded_text(progress.map_id, 64) || progress.checkpoint_map.size() > 64 ||
      progress.checkpoint_id.size() > 128 || progress.tier < 0 ||
      progress.last_touched > 9223372036854775807ULL ||
      progress.death_count > 9223372036854775807ULL) {
    throw std::invalid_argument("Invalid world progress");
  }
  std::lock_guard lock(mutex_);
  Transaction transaction(db_);
  Statement visit(db_, "INSERT INTO visited_maps(account,map_id) VALUES(?1,?2) ON CONFLICT DO NOTHING");
  visit.text(db_, 1, token);
  visit.text(db_, 2, progress.map_id);
  visit.step(db_);
  if (sqlite3_changes(db_) != 0) {
    Statement version(db_, "UPDATE profiles SET version=version+1 WHERE account=?1 "
                           "AND version<9223372036854775807");
    version.text(db_, 1, token);
    version.step(db_);
    if (sqlite3_changes(db_) != 1) throw std::runtime_error("Profile version exhausted");
  }
  Statement update(
      db_,
      "INSERT INTO world_progress(account,map_id,checkpoint_map,checkpoint_id,tier,last_touched,death_count,eligible) "
      "VALUES(?1,?2,?3,?4,?5,?6,?7,?8) ON CONFLICT(account) DO UPDATE SET "
      "map_id=excluded.map_id,checkpoint_map=excluded.checkpoint_map,checkpoint_id=excluded.checkpoint_id,"
      "tier=excluded.tier,last_touched=excluded.last_touched,death_count=excluded.death_count,eligible=excluded.eligible");
  update.text(db_, 1, token);
  update.text(db_, 2, progress.map_id);
  update.text(db_, 3, progress.checkpoint_map);
  update.text(db_, 4, progress.checkpoint_id);
  update.integer(db_, 5, progress.tier);
  update.integer(db_, 6, static_cast<std::int64_t>(progress.last_touched));
  update.integer(db_, 7, static_cast<std::int64_t>(progress.death_count));
  update.integer(db_, 8, progress.eligible);
  update.step(db_);
  transaction.commit();
}

namespace {
std::string member_guild(sqlite3* db, const std::string& account) {
  Statement query(db, "SELECT guild_id FROM guild_members WHERE account=?1");
  query.text(db, 1, account);
  return query.step(db) == SQLITE_ROW ? column_text(query.value, 0) : std::string{};
}
std::optional<Guild> read_guild(sqlite3* db, const std::string& id) {
  Statement query(db, "SELECT id,name,tag,motd,leader FROM guilds WHERE id=?1");
  query.text(db, 1, id);
  if (query.step(db) != SQLITE_ROW) return std::nullopt;
  Guild result{column_text(query.value, 0), column_text(query.value, 1),
               column_text(query.value, 2), column_text(query.value, 3),
               column_text(query.value, 4), {}};
  Statement members(db, "SELECT p.account,p.name,p.experience FROM guild_members m "
                        "JOIN profiles p ON p.account=m.account WHERE m.guild_id=?1 "
                        "ORDER BY (p.account=(SELECT leader FROM guilds WHERE id=?1)) DESC,p.account");
  members.text(db, 1, id);
  while (members.step(db) == SQLITE_ROW) {
    result.members.push_back({column_text(members.value, 0), column_text(members.value, 1),
                              sqlite3_column_int64(members.value, 2)});
  }
  return result;
}
std::optional<std::string> social_name(sqlite3* db, const std::string& account) {
  Statement query(db, "SELECT name FROM profiles WHERE account=?1");
  query.text(db, 1, account);
  if (query.step(db) != SQLITE_ROW) return std::nullopt;
  return column_text(query.value, 0);
}
std::int64_t social_now(sqlite3* db) {
  Statement query(db, "SELECT CAST(strftime('%s','now') AS INTEGER)");
  query.step(db);
  return sqlite3_column_int64(query.value, 0);
}
bool valid_guild_tag(const std::string& tag) {
  return tag.size() >= 2 && tag.size() <= 4 &&
         std::all_of(tag.begin(), tag.end(), [](unsigned char ch) {
           return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                  (ch >= '0' && ch <= '9');
         });
}
bool valid_motd(const std::string& text) {
  if (text.size() > 1024) return false;
  std::size_t characters{};
  for (std::size_t i = 0; i < text.size();) {
    const auto first = static_cast<unsigned char>(text[i++]);
    std::uint32_t value{};
    unsigned continuation{};
    if (first < 0x80) {
      if ((first < 0x20 && first != '\n') || first == 0x7f) return false;
      value = first;
    } else if (first >= 0xc2 && first <= 0xdf) {
      value = first & 0x1f; continuation = 1;
    } else if (first >= 0xe0 && first <= 0xef) {
      value = first & 0x0f; continuation = 2;
    } else if (first >= 0xf0 && first <= 0xf4) {
      value = first & 0x07; continuation = 3;
    } else {
      return false;
    }
    const auto width = continuation;
    while (continuation--) {
      if (i == text.size()) return false;
      const auto next = static_cast<unsigned char>(text[i++]);
      if ((next & 0xc0) != 0x80) return false;
      value = (value << 6) | (next & 0x3f);
    }
    if ((width == 2 && value < 0x800) || (width == 3 && value < 0x10000) ||
        (value >= 0xd800 && value <= 0xdfff) || value > 0x10ffff || ++characters > 256) {
      return false;
    }
  }
  return true;
}
// A local storage bound, not a reconstruction of the official guild capacity.
constexpr std::size_t social_storage_limit = 1024;
constexpr std::size_t guild_member_limit = 100;  // Frozen native guild roster capacity.
}

std::optional<std::string> Guests::account_by_name(const std::string& value) const {
  std::lock_guard lock(mutex_);
  Statement query(db_, "SELECT account FROM profiles WHERE name=?1 COLLATE NOCASE");
  query.text(db_, 1, value);
  if (query.step(db_) != SQLITE_ROW) return std::nullopt;
  return column_text(query.value, 0);
}
std::optional<std::string> Guests::account_by_public_id(const std::string& id) const {
  if (id.size() != 64 || id.find_first_not_of("0123456789abcdef") != std::string::npos) {
    return std::nullopt;
  }
  std::lock_guard lock(mutex_);
  Statement query(db_, "SELECT account FROM profiles ORDER BY account");
  while (query.step(db_) == SQLITE_ROW) {
    auto account = column_text(query.value, 0);
    if (core::sha256_hex("passkey-user/1:" + account) == id) return account;
  }
  return std::nullopt;
}
std::optional<Guild> Guests::guild(const std::string& token) const {
  std::lock_guard lock(mutex_);
  return read_guild(db_, member_guild(db_, token));
}
std::optional<Guild> Guests::guild_invite(const std::string& token) const {
  std::lock_guard lock(mutex_);
  Statement query(db_, "SELECT guild_id FROM guild_invites WHERE account=?1 AND "
                       "expires_at>CAST(strftime('%s','now') AS INTEGER)");
  query.text(db_, 1, token);
  if (query.step(db_) != SQLITE_ROW) return std::nullopt;
  return read_guild(db_, column_text(query.value, 0));
}
SocialResult Guests::create_guild(const std::string& actor, const std::string& name_value,
                                  const std::string& tag) {
  if (!valid_nickname(name_value)) return {false, "invalid-guild-name"};
  if (!valid_guild_tag(tag)) return {false, "invalid-guild-tag"};
  std::lock_guard lock(mutex_);
  Transaction transaction(db_);
  const auto actor_name = social_name(db_, actor);
  if (!actor_name) return {false, "unknown-account"};
  if (actor_name->empty()) return {false, "name-required"};
  if (!member_guild(db_, actor).empty()) return {false, "already-in-guild"};
  Statement taken(db_, "SELECT id FROM guilds WHERE tag=?1 COLLATE NOCASE");
  taken.text(db_, 1, tag);
  if (taken.step(db_) == SQLITE_ROW) return {false, "guild-tag-taken"};
  const auto id = random_token();
  Statement create(db_, "INSERT INTO guilds(id,name,tag,leader) VALUES(?1,?2,?3,?4)");
  create.text(db_, 1, id); create.text(db_, 2, name_value);
  create.text(db_, 3, tag); create.text(db_, 4, actor); create.step(db_);
  Statement member(db_, "INSERT INTO guild_members(account,guild_id) VALUES(?1,?2)");
  member.text(db_, 1, actor); member.text(db_, 2, id); member.step(db_);
  Statement clear(db_, "DELETE FROM guild_invites WHERE account=?1");
  clear.text(db_, 1, actor); clear.step(db_);
  transaction.commit();
  return {true, {}};
}
SocialResult Guests::invite_guild(const std::string& actor, const std::string& target,
                                  std::int64_t lifetime_seconds) {
  if (actor == target) return {false, "target-self"};
  if (lifetime_seconds < 1 || lifetime_seconds > 86400) return {false, "invalid-invite-lifetime"};
  std::lock_guard lock(mutex_);
  Transaction transaction(db_);
  const auto current = read_guild(db_, member_guild(db_, actor));
  if (!current) return {false, "not-in-guild"};
  if (current->leader != actor) return {false, "must-be-leader"};
  if (current->members.size() >= guild_member_limit) return {false, "guild-full"};
  const auto target_name = social_name(db_, target);
  if (!target_name) return {false, "target-not-found"};
  if (target_name->empty()) return {false, "name-required"};
  if (!member_guild(db_, target).empty()) return {false, "already-in-guild"};
  const auto now = social_now(db_);
  Statement pending(db_, "SELECT expires_at FROM guild_invites WHERE account=?1");
  pending.text(db_, 1, target);
  if (pending.step(db_) == SQLITE_ROW && sqlite3_column_int64(pending.value, 0) > now) {
    return {false, "pending-guild-invite"};
  }
  Statement invite(db_, "INSERT INTO guild_invites(account,guild_id,expires_at) VALUES(?1,?2,?3) "
                        "ON CONFLICT(account) DO UPDATE SET guild_id=excluded.guild_id, "
                        "expires_at=excluded.expires_at");
  invite.text(db_, 1, target); invite.text(db_, 2, current->id);
  invite.integer(db_, 3, now + lifetime_seconds); invite.step(db_);
  transaction.commit();
  return {true, {}};
}
SocialResult Guests::accept_guild(const std::string& actor) {
  std::lock_guard lock(mutex_);
  Transaction transaction(db_);
  const auto actor_name = social_name(db_, actor);
  if (!actor_name) return {false, "unknown-account"};
  if (actor_name->empty()) return {false, "name-required"};
  if (!member_guild(db_, actor).empty()) return {false, "already-in-guild"};
  Statement invite(db_, "SELECT guild_id FROM guild_invites WHERE account=?1 AND "
                        "expires_at>CAST(strftime('%s','now') AS INTEGER)");
  invite.text(db_, 1, actor);
  if (invite.step(db_) != SQLITE_ROW) return {false, "guild-invite-expired"};
  const auto current = read_guild(db_, column_text(invite.value, 0));
  if (!current) return {false, "guild-invite-expired"};
  if (current->members.size() >= guild_member_limit) return {false, "guild-full"};
  Statement member(db_, "INSERT INTO guild_members(account,guild_id) VALUES(?1,?2)");
  member.text(db_, 1, actor); member.text(db_, 2, current->id); member.step(db_);
  Statement clear(db_, "DELETE FROM guild_invites WHERE account=?1");
  clear.text(db_, 1, actor); clear.step(db_);
  transaction.commit();
  return {true, {}};
}
SocialResult Guests::leave_guild(const std::string& actor) {
  std::lock_guard lock(mutex_);
  Transaction transaction(db_);
  const auto current = read_guild(db_, member_guild(db_, actor));
  if (!current) return {false, "not-in-guild"};
  if (current->leader == actor) {
    if (current->members.size() != 1) return {false, "leader-cannot-leave"};
    Statement erase(db_, "DELETE FROM guilds WHERE id=?1");
    erase.text(db_, 1, current->id); erase.step(db_);
  } else {
    Statement erase(db_, "DELETE FROM guild_members WHERE account=?1");
    erase.text(db_, 1, actor); erase.step(db_);
  }
  transaction.commit();
  return {true, {}};
}
SocialResult Guests::kick_guild(const std::string& actor, const std::string& target) {
  if (actor == target) return {false, "guild-cannot-kick-self"};
  std::lock_guard lock(mutex_);
  Transaction transaction(db_);
  const auto current = read_guild(db_, member_guild(db_, actor));
  if (!current) return {false, "not-in-guild"};
  if (current->leader != actor) return {false, "must-be-leader"};
  if (member_guild(db_, target) != current->id) return {false, "target-not-in-guild"};
  Statement erase(db_, "DELETE FROM guild_members WHERE account=?1");
  erase.text(db_, 1, target); erase.step(db_);
  transaction.commit();
  return {true, {}};
}
SocialResult Guests::transfer_guild(const std::string& actor, const std::string& target) {
  if (actor == target) return {false, "target-self"};
  std::lock_guard lock(mutex_);
  Transaction transaction(db_);
  const auto current = read_guild(db_, member_guild(db_, actor));
  if (!current) return {false, "not-in-guild"};
  if (current->leader != actor) return {false, "must-be-leader"};
  if (member_guild(db_, target) != current->id) return {false, "target-not-in-guild"};
  Statement update(db_, "UPDATE guilds SET leader=?1 WHERE id=?2");
  update.text(db_, 1, target); update.text(db_, 2, current->id); update.step(db_);
  transaction.commit();
  return {true, {}};
}
SocialResult Guests::set_guild_motd(const std::string& actor, const std::string& text) {
  if (!valid_motd(text)) return {false, "invalid-guild-motd"};
  std::lock_guard lock(mutex_);
  Transaction transaction(db_);
  const auto current = read_guild(db_, member_guild(db_, actor));
  if (!current) return {false, "not-in-guild"};
  if (current->leader != actor) return {false, "must-be-leader"};
  Statement update(db_, "UPDATE guilds SET motd=?1 WHERE id=?2");
  update.text(db_, 1, text); update.text(db_, 2, current->id); update.step(db_);
  transaction.commit();
  return {true, {}};
}
std::vector<std::string> Guests::blocked_accounts(const std::string& actor) const {
  std::lock_guard lock(mutex_);
  Statement query(db_, "SELECT target FROM blocked_accounts WHERE account=?1 ORDER BY target");
  query.text(db_, 1, actor);
  std::vector<std::string> result;
  while (query.step(db_) == SQLITE_ROW) result.push_back(column_text(query.value, 0));
  return result;
}
SocialResult Guests::set_blocked(const std::string& actor, const std::string& target, bool blocked) {
  if (actor == target) return {false, "target-self"};
  std::lock_guard lock(mutex_);
  Transaction transaction(db_);
  if (!social_name(db_, actor)) return {false, "unknown-account"};
  if (!social_name(db_, target)) return {false, "target-not-found"};
  if (blocked) {
    Statement count(db_, "SELECT count(*) FROM blocked_accounts WHERE account=?1 AND target<>?2");
    count.text(db_, 1, actor); count.text(db_, 2, target); count.step(db_);
    if (sqlite3_column_int64(count.value, 0) >= static_cast<std::int64_t>(social_storage_limit)) {
      return {false, "block-list-full"};
    }
    Statement insert(db_, "INSERT INTO blocked_accounts(account,target) VALUES(?1,?2) "
                          "ON CONFLICT DO NOTHING");
    insert.text(db_, 1, actor); insert.text(db_, 2, target); insert.step(db_);
  } else {
    Statement erase(db_, "DELETE FROM blocked_accounts WHERE account=?1 AND target=?2");
    erase.text(db_, 1, actor); erase.text(db_, 2, target); erase.step(db_);
    if (sqlite3_changes(db_) == 0) return {false, "blocked-player-not-found"};
  }
  transaction.commit();
  return {true, {}};
}
std::size_t Guests::clear_blocks(const std::string& actor) {
  std::lock_guard lock(mutex_);
  Statement erase(db_, "DELETE FROM blocked_accounts WHERE account=?1");
  erase.text(db_, 1, actor); erase.step(db_);
  return static_cast<std::size_t>(sqlite3_changes(db_));
}
}  // namespace florr::store
