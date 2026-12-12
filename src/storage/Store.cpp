#include "Store.h"

#include "appearance/SkinKey.h"
#include "protocol/Packets.h"

#include <sqlite3.h>

#include <array>
#include <format>
#include <stdexcept>

namespace leviskull {
namespace {

constexpr auto kSchema = R"sql(
    CREATE TABLE skins (
        id TEXT PRIMARY KEY NOT NULL,
        payload BLOB NOT NULL
    ) STRICT, WITHOUT ROWID;
    CREATE TABLE heads (
        dim TEXT NOT NULL, x INTEGER NOT NULL, y INTEGER NOT NULL, z INTEGER NOT NULL,
        skin TEXT NOT NULL REFERENCES skins(id),
        yaw REAL NOT NULL, dx INTEGER NOT NULL, dz INTEGER NOT NULL,
        PRIMARY KEY (dim, x, z, y)
    ) STRICT, WITHOUT ROWID;
)sql";

void check(sqlite3* db, int result, std::string_view operation) {
    if (result != SQLITE_OK) {
        const char* message = db ? sqlite3_errmsg(db) : sqlite3_errstr(result);
        throw std::runtime_error(std::format("SQLite {}: {}", operation, message));
    }
}

void execute(sqlite3* db, const char* sql, std::string_view operation) {
    check(db, sqlite3_exec(db, sql, nullptr, nullptr, nullptr), operation);
}

class WriteTransaction {
public:
    explicit WriteTransaction(sqlite3* db) : mDb(db) { execute(mDb, "BEGIN IMMEDIATE", "begin write"); }
    WriteTransaction(const WriteTransaction&)            = delete;
    WriteTransaction& operator=(const WriteTransaction&) = delete;

    ~WriteTransaction() {
        if (mDb) {
            sqlite3_exec(mDb, "ROLLBACK", nullptr, nullptr, nullptr);
        }
    }

    void commit() {
        execute(mDb, "COMMIT", "commit write");
        mDb = nullptr;
    }

private:
    sqlite3* mDb;
};

class Statement {
public:
    Statement(sqlite3* db, const char* sql) : mDb(db) {
        sqlite3_stmt* statement = nullptr;
        const auto    result    = sqlite3_prepare_v3(db, sql, -1, SQLITE_PREPARE_PERSISTENT, &statement, nullptr);
        mStatement.reset(statement);
        check(db, result, "prepare");
    }

    class Use {
    public:
        explicit Use(const Statement& stmt) : mStatement(stmt) {}
        Use(const Use&)            = delete;
        Use& operator=(const Use&) = delete;
        ~Use() {
            sqlite3_reset(mStatement.get());
            sqlite3_clear_bindings(mStatement.get());
        }
        const Statement* operator->() const noexcept { return &mStatement; }
        const Statement& operator*() const noexcept { return mStatement; }

    private:
        const Statement& mStatement;
    };

    [[nodiscard]] Use use() const { return Use(*this); }

    void bind(int index, std::string_view value) const {
        check(mDb,
              sqlite3_bind_text64(get(), index, value.data(), value.size(), SQLITE_TRANSIENT, SQLITE_UTF8),
              "bind text");
    }

    void bind(int index, int value) const { bind(index, static_cast<sqlite3_int64>(value)); }
    void bind(int index, sqlite3_int64 value) const {
        check(mDb, sqlite3_bind_int64(get(), index, value), "bind integer");
    }
    void bind(int index, double value) const { check(mDb, sqlite3_bind_double(get(), index, value), "bind real"); }
    // The only caller is writeSkin: its payload remains alive until the Use releases this binding.
    void bindBlob(int index, std::string_view value) const {
        check(mDb, sqlite3_bind_blob64(get(), index, value.data(), value.size(), SQLITE_STATIC), "bind blob");
    }

    [[nodiscard]] bool next() const {
        const auto result = sqlite3_step(get());
        if (result == SQLITE_ROW) {
            return true;
        }
        if (result != SQLITE_DONE) {
            check(mDb, result, "step");
        }
        return false;
    }
    void execute() const {
        if (next()) {
            throw std::logic_error("Unexpected SQLite result row");
        }
    }

    [[nodiscard]] int         integer(int idx) const { return sqlite3_column_int(get(), idx); }
    [[nodiscard]] double      real(int idx) const { return sqlite3_column_double(get(), idx); }
    [[nodiscard]] std::string text(int idx) const {
        const auto* value = reinterpret_cast<const char*>(sqlite3_column_text(get(), idx));
        return value ? std::string(value, static_cast<std::size_t>(sqlite3_column_bytes(get(), idx))) : std::string{};
    }
    [[nodiscard]] std::string_view blob(int idx) const {
        const auto* value = static_cast<const char*>(sqlite3_column_blob(get(), idx));
        return value ? std::string_view(value, static_cast<std::size_t>(sqlite3_column_bytes(get(), idx)))
                     : std::string_view{};
    }

private:
    [[nodiscard]] sqlite3_stmt* get() const noexcept { return mStatement.get(); }

    sqlite3*                                                   mDb;
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> mStatement{nullptr, sqlite3_finalize};
};

std::pair<int, int> identity(sqlite3* db) {
    const Statement stmt(db, "SELECT application_id, user_version FROM pragma_application_id, pragma_user_version");
    if (!stmt.next()) {
        throw std::runtime_error("LeviSkull: database identity is unavailable");
    }
    return {stmt.integer(0), stmt.integer(1)};
}

bool empty(sqlite3* db) {
    const Statement stmt(db, "SELECT 1 FROM sqlite_schema LIMIT 1");
    return !stmt.next();
}

void initSchema(sqlite3* db) {
    constexpr std::pair expected{kStoreApplicationId, kStoreRevision};
    constexpr std::pair unclaimed{0, 0};
    const auto          current = identity(db);
    if (current == expected) {
        return;
    }
    constexpr auto unsupported = "LeviSkull: unsupported database format; only a new LeviSkull database is supported";
    if (current != unclaimed || !empty(db)) {
        throw std::runtime_error(unsupported);
    }

    WriteTransaction transaction(db);
    const auto       locked = identity(db);
    if (locked != expected) {
        if (locked != unclaimed || !empty(db)) {
            throw std::runtime_error(unsupported);
        }
        execute(db, kSchema, "create LeviSkull schema");
        const auto flags =
            std::format("PRAGMA application_id={}; PRAGMA user_version={};", kStoreApplicationId, kStoreRevision);
        execute(db, flags.c_str(), "mark LeviSkull format");
    }
    transaction.commit();
}

void bindPosition(const Statement& stmt, std::string_view dimension, BlockPos pos) {
    stmt.bind(1, dimension);
    stmt.bind(2, pos.x);
    stmt.bind(3, pos.y);
    stmt.bind(4, pos.z);
}

void bindChunk(const Statement& stmt, std::string_view dimension, ChunkPos chunk) {
    stmt.bind(1, dimension);
    stmt.bind(2, static_cast<sqlite3_int64>(chunk.x) * 16);
    stmt.bind(3, static_cast<sqlite3_int64>(chunk.z) * 16);
}

} // namespace

struct Store::Queries {
    explicit Queries(sqlite3* db)
        : write_skin(db, "INSERT INTO skins(id,payload) VALUES(?1,?2) ON CONFLICT(id) DO NOTHING"),
          has_skin(db, "SELECT 1 FROM skins WHERE id=?1"),
          read_skin(db, "SELECT payload FROM skins WHERE id=?1 AND length(payload) BETWEEN 1 AND ?2"),
          set_head(db,
                   "INSERT INTO heads(dim,x,y,z,skin,yaw,dx,dz) VALUES(?1,?2,?3,?4,?5,?6,?7,?8) "
                   "ON CONFLICT(dim,x,z,y) DO UPDATE SET skin=excluded.skin, yaw=excluded.yaw, "
                   "dx=excluded.dx, dz=excluded.dz"),
          erase_head(db, "DELETE FROM heads WHERE dim=?1 AND x=?2 AND y=?3 AND z=?4"),
          has_heads(db,
                    "SELECT 1 FROM heads WHERE dim=?1 AND x BETWEEN ?2 AND ?2+15 "
                    "AND z BETWEEN ?3 AND ?3+15 LIMIT 1"),
          load_chunk(db,
                     "SELECT x,y,z,skin,yaw,dx,dz FROM heads WHERE dim=?1 AND x BETWEEN ?2 AND ?2+15 "
                     "AND z BETWEEN ?3 AND ?3+15") {}
    Statement write_skin, has_skin, read_skin, set_head, erase_head, has_heads, load_chunk;
};

void Store::CloseDatabase::operator()(sqlite3* db) const noexcept {
    sqlite3_close(db);
}

Store::Store(const std::filesystem::path& path) {
    const auto utf8   = path.u8string();
    sqlite3*   db     = nullptr;
    const auto result = sqlite3_open_v2(
        reinterpret_cast<const char*>(utf8.c_str()), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    mDb.reset(db);
    check(db, result, "open");
    check(db, sqlite3_busy_timeout(db, 100), "set busy timeout");
    initSchema(db);
    execute(db, "PRAGMA foreign_keys=ON; PRAGMA trusted_schema=OFF;", "configure connection");
    mQueries = std::make_unique<Queries>(db);
}

Store::~Store() = default;

void Store::writeSkin(std::string_view key, std::string_view payload) {
    const auto stmt = mQueries->write_skin.use();
    stmt->bind(1, key);
    stmt->bindBlob(2, payload);
    stmt->execute();
}

void Store::saveClassic(const Texture& texture) {
    writeClassic({texture.skin.rgba, texture.skin.slim}, texture.key);
}

std::string Store::saveClassic(ClassicSkinView skin) {
    return writeClassic(skin, std::nullopt);
}

std::string Store::writeClassic(ClassicSkinView skin, std::optional<std::string_view> expectedKey) {
    if (!textureWidth(skin.rgba.size())) {
        throw std::invalid_argument("Invalid classic skin size");
    }
    std::string payload;
    payload.reserve(1 + skin.rgba.size());
    payload.push_back(skin.slim ? '\1' : '\0');
    payload.append(skin.rgba);
    // Hash exactly the snapshot being bound, not a second read of the native atlas.
    auto key = classicSkinKey(std::string_view(payload).substr(1), skin.slim);
    if (expectedKey && key != *expectedKey) {
        throw std::invalid_argument("Classic skin payload does not match its key");
    }
    writeSkin(key, payload);
    return key;
}

std::optional<std::string> Store::savePersona(const AvatarAppearance& appearance) {
    if (!appearance.persona) {
        return std::nullopt;
    }
    auto       key  = avatarSkinId(appearance.before_full_id, appearance.after_full_id, true);
    const auto wire = protocol::serializePersonaSkin(appearance, key);
    if (!validStoredPersona(key, wire)) {
        return std::nullopt;
    }
    writeSkin(key, wire);
    return key;
}

std::optional<std::string> Store::saveModel(const HeadModel& model) {
    if (model.rgba.size() != kModelRgbaSize || model.geometry.empty() || model.geometry.size() > kMaxModelGeometry) {
        return std::nullopt;
    }
    const auto payload = model.rgba + model.geometry;
    auto       key     = std::string(skinPrefix(SkinKind::Model)) + sha256(payload);
    writeSkin(key, payload);
    return key;
}

bool Store::hasSkin(std::string_view key) const {
    if (!skinKind(key)) {
        return false;
    }
    const auto stmt = mQueries->has_skin.use();
    stmt->bind(1, key);
    return stmt->next();
}

namespace {

// Materialize either a stored asset or a ready-to-send visual before SQLite releases the BLOB.
template <typename Result, typename Classic, typename Persona>
std::optional<Result> readSkin(const Statement& query, SkinKeyView key, Classic classic, Persona persona) {
    const auto           kind = key.kind();
    constexpr std::array limits{
        1 + 128 * 128 * 4, static_cast<int>(kMaxStoredPersona), static_cast<int>(kModelRgbaSize + kMaxModelGeometry)};
    const auto stmt = query.use();
    stmt->bind(1, key.text());
    stmt->bind(2, limits[static_cast<std::size_t>(kind)]);
    if (!stmt->next()) {
        return std::nullopt;
    }

    const auto payload = stmt->blob(0);
    if (payload.empty()) {
        return std::nullopt;
    }
    switch (kind) {
    case SkinKind::Classic: {
        if (payload.front() != '\0' && payload.front() != '\1') {
            return std::nullopt;
        }
        const bool slim = payload.front() != '\0';
        const auto rgba = payload.substr(1);
        if (!textureWidth(rgba.size()) || classicSkinKey(rgba, slim) != key.text()) {
            return std::nullopt;
        }
        return classic(rgba, slim);
    }
    case SkinKind::Persona:
        return persona(payload);
    case SkinKind::Model:
        if (payload.size() > kModelRgbaSize && key.text().substr(skinPrefix(kind).size()) == sha256(payload)) {
            return HeadModel{std::string(payload.substr(kModelRgbaSize)),
                             std::string(payload.substr(0, kModelRgbaSize))};
        }
        break;
    }
    return std::nullopt;
}

} // namespace

std::optional<StoredSkin> Store::loadSkin(std::string_view key) const {
    const auto parsed = SkinKeyView::parse(key);
    if (!parsed) {
        return std::nullopt;
    }
    return readSkin<StoredSkin>(
        mQueries->read_skin,
        *parsed,
        [](std::string_view rgba, bool slim) { return ClassicSkin{std::string(rgba), slim}; },
        [key](std::string_view payload) { return readStoredPersona(key, payload); });
}

std::optional<SkinVisual>
Store::loadVisual(SkinKeyView key, bool masked, std::unique_ptr<PersonaPatch>& alternate) const {
    return readSkin<SkinVisual>(
        mQueries->read_skin,
        key,
        [key](std::string_view rgba, bool slim) {
            return ClassicVisual{protocol::serializeClassicSkin(key.text(), rgba, protocol::kSkinEngineVersion, slim)};
        },
        [&](std::string_view payload) -> std::optional<PersonaVisual> {
            auto projected = projectPersona(key.text(), payload, masked);
            if (!projected) {
                return std::nullopt;
            }
            alternate = std::move(projected->alternate);
            return PersonaVisual{std::move(projected->wire)};
        });
}

void Store::setHead(std::string_view dimension, BlockPos pos, const Head& head) {
    if (!skinKind(head.skin_key)) {
        throw std::invalid_argument("Invalid LeviSkull placement key");
    }
    const auto stmt = mQueries->set_head.use();
    bindPosition(*stmt, dimension, pos);
    stmt->bind(5, head.skin_key);
    stmt->bind(6, static_cast<double>(head.facing.yaw));
    stmt->bind(7, head.facing.dx);
    stmt->bind(8, head.facing.dz);
    stmt->execute();
}

void Store::eraseHead(std::string_view dimension, BlockPos pos) {
    const auto stmt = mQueries->erase_head.use();
    bindPosition(*stmt, dimension, pos);
    stmt->execute();
}

void Store::writeHeads(std::string_view dimension, std::span<const HeadEdit> edits) {
    // A single statement already has an implicit SQLite transaction.
    std::optional<WriteTransaction> transaction;
    if (edits.size() > 1) {
        transaction.emplace(mDb.get());
    }
    for (const auto& edit : edits) {
        if (edit.placement) {
            setHead(dimension, edit.pos, *edit.placement);
        } else {
            eraseHead(dimension, edit.pos);
        }
    }
    if (transaction) {
        transaction->commit();
    }
}

std::vector<std::pair<std::string, ChunkPos>> Store::occupiedChunks() const {
    const Statement                               stmt(mDb.get(), "SELECT DISTINCT dim, x >> 4, z >> 4 FROM heads");
    std::vector<std::pair<std::string, ChunkPos>> result;
    while (stmt.next()) {
        result.emplace_back(stmt.text(0), ChunkPos{stmt.integer(1), stmt.integer(2)});
    }
    return result;
}

bool Store::hasHeads(std::string_view dimension, ChunkPos chunk) const {
    const auto stmt = mQueries->has_heads.use();
    bindChunk(*stmt, dimension, chunk);
    return stmt->next();
}

ChunkHeads Store::loadChunk(std::string_view dimension, ChunkPos chunk) const {
    const auto stmt = mQueries->load_chunk.use();
    bindChunk(*stmt, dimension, chunk);
    ChunkHeads heads;
    while (stmt->next()) {
        auto key = stmt->text(3);
        if (!skinKind(key)) {
            continue;
        }
        heads.emplace_back(
            BlockPos{stmt->integer(0), stmt->integer(1), stmt->integer(2)},
            Head{std::move(key), {static_cast<float>(stmt->real(4)), stmt->integer(5), stmt->integer(6)}});
    }
    return heads;
}

} // namespace leviskull
