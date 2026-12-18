#include "wm/core/LibraryStore.h"

#include "wm/core/Json.h"

#include "sqlite3.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <random>
#include <sstream>

namespace wm::core {
namespace {

constexpr std::uint64_t kFnvOffset = 14695981039346656037ull;
constexpr std::uint64_t kFnvPrime = 1099511628211ull;

std::string ReadFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool WriteFileAtomic(const std::string& path, const std::string& content) {
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            return false;
        }
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.flush();
        if (!out) {
            return false;
        }
    }
    std::remove(path.c_str());
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

bool FileExists(const std::string& path) {
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        return false;
    }
    std::fclose(file);
    return true;
}

json::Value ToJson(const TrackRecord& t) {
    json::Object o;
    o["id"] = json::Value(t.id);
    o["title"] = json::Value(t.title);
    o["artist"] = json::Value(t.artist);
    o["album"] = json::Value(t.album);
    o["filePath"] = json::Value(t.filePath);
    o["lyricPath"] = json::Value(t.lyricPath);
    o["durationMs"] = json::Value(t.durationMs);
    o["dateAdded"] = json::Value(t.dateAdded);
    o["lastPlayed"] = json::Value(t.lastPlayed);
    o["playCount"] = json::Value(t.playCount);
    o["favorite"] = json::Value(t.favorite);
    o["bitrateKbps"] = json::Value(static_cast<std::int64_t>(t.bitrateKbps));
    o["fileSize"] = json::Value(static_cast<std::int64_t>(t.fileSize));
    return json::Value(std::move(o));
}

TrackRecord TrackFromJson(const json::Value& v) {
    TrackRecord t;
    t.id = v.Find("id") ? v.Find("id")->asString() : std::string();
    t.title = v.Find("title") ? v.Find("title")->asString() : std::string();
    t.artist = v.Find("artist") ? v.Find("artist")->asString() : std::string();
    t.album = v.Find("album") ? v.Find("album")->asString() : std::string();
    t.filePath = v.Find("filePath") ? v.Find("filePath")->asString() : std::string();
    t.lyricPath = v.Find("lyricPath") ? v.Find("lyricPath")->asString() : std::string();
    t.durationMs = v.Find("durationMs") ? v.Find("durationMs")->asInt() : 0;
    t.dateAdded = v.Find("dateAdded") ? v.Find("dateAdded")->asInt() : 0;
    t.lastPlayed = v.Find("lastPlayed") ? v.Find("lastPlayed")->asInt() : 0;
    t.playCount = static_cast<int>(v.Find("playCount") ? v.Find("playCount")->asInt() : 0);
    t.favorite = v.Find("favorite") ? v.Find("favorite")->asBool() : false;
    t.bitrateKbps = static_cast<std::uint32_t>(v.Find("bitrateKbps") ? v.Find("bitrateKbps")->asInt() : 0);
    t.fileSize = static_cast<std::uint64_t>(v.Find("fileSize") ? v.Find("fileSize")->asInt() : 0);
    return t;
}

json::Value ToJson(const PlaylistRecord& p) {
    json::Array ids;
    ids.reserve(p.trackIds.size());
    for (const auto& id : p.trackIds) {
        ids.push_back(json::Value(id));
    }
    json::Object o;
    o["id"] = json::Value(p.id);
    o["name"] = json::Value(p.name);
    o["kind"] = json::Value(static_cast<std::int64_t>(p.kind));
    o["createdAt"] = json::Value(p.createdAt);
    o["trackIds"] = json::Value(std::move(ids));
    return json::Value(std::move(o));
}

PlaylistRecord PlaylistFromJson(const json::Value& v) {
    PlaylistRecord p;
    p.id = v.Find("id") ? v.Find("id")->asString() : std::string();
    p.name = v.Find("name") ? v.Find("name")->asString() : std::string();
    p.kind = static_cast<PlaylistKind>(static_cast<int>(v.Find("kind") ? v.Find("kind")->asInt() : 0));
    p.createdAt = v.Find("createdAt") ? v.Find("createdAt")->asInt() : 0;
    if (const json::Value* ids = v.Find("trackIds")) {
        for (const auto& id : ids->asArray()) {
            p.trackIds.push_back(id.asString());
        }
    }
    return p;
}

LibraryData LibraryFromJson(const json::Value& root) {
    LibraryData loaded;
    loaded.version = static_cast<int>(root.Find("version") ? root.Find("version")->asInt() : 1);

    if (const json::Value* folders = root.Find("scanFolders")) {
        for (const auto& f : folders->asArray()) {
            loaded.scanFolders.push_back(f.asString());
        }
    }
    if (const json::Value* tracks = root.Find("tracks")) {
        for (const auto& t : tracks->asArray()) {
            loaded.tracks.push_back(TrackFromJson(t));
        }
    }
    if (const json::Value* playlists = root.Find("playlists")) {
        for (const auto& p : playlists->asArray()) {
            loaded.playlists.push_back(PlaylistFromJson(p));
        }
    }
    return loaded;
}

std::int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}

// ---------------------------------------------------------------------------
// SQLite plumbing
// ---------------------------------------------------------------------------

bool ExecDb(sqlite3* db, const char* sql, std::string* error) {
    char* message = nullptr;
    const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &message);
    if (rc != SQLITE_OK) {
        if (error) {
            *error = message != nullptr ? message : sqlite3_errmsg(db);
        }
        sqlite3_free(message);
        return false;
    }
    return true;
}

/// RAII prepared statement so early returns cannot leak one.
class Stmt {
public:
    Stmt() noexcept = default;
    ~Stmt() { sqlite3_finalize(m_stmt); }
    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;

    bool Prepare(sqlite3* db, const char* sql) {
        m_ok = sqlite3_prepare_v2(db, sql, -1, &m_stmt, nullptr) == SQLITE_OK;
        return m_ok;
    }
    explicit operator bool() const noexcept { return m_ok; }

    void BindText(int index, const std::string& value) {
        sqlite3_bind_text(m_stmt, index, value.c_str(),
                          static_cast<int>(value.size()), SQLITE_TRANSIENT);
    }
    void BindInt(int index, std::int64_t value) {
        sqlite3_bind_int64(m_stmt, index, value);
    }

    bool Step() { return m_ok && sqlite3_step(m_stmt) == SQLITE_ROW; }
    bool Run() { return m_ok && sqlite3_step(m_stmt) == SQLITE_DONE; }
    /// Rewinds after Run() so the same statement can fire again.
    void Reset() {
        sqlite3_reset(m_stmt);
        sqlite3_clear_bindings(m_stmt);
    }

    std::string Text(int column) const {
        const auto* text = reinterpret_cast<const unsigned char*>(
            sqlite3_column_text(m_stmt, column));
        if (text == nullptr) {
            return {};
        }
        return std::string(reinterpret_cast<const char*>(text),
                           static_cast<std::size_t>(sqlite3_column_bytes(m_stmt, column)));
    }
    std::int64_t Int(int column) const { return sqlite3_column_int64(m_stmt, column); }

private:
    sqlite3_stmt* m_stmt = nullptr;
    bool m_ok = false;
};

constexpr char kSchemaSql[] = R"SQL(
CREATE TABLE IF NOT EXISTS tracks(
  id TEXT PRIMARY KEY,
  title TEXT NOT NULL DEFAULT '',
  artist TEXT NOT NULL DEFAULT '',
  album TEXT NOT NULL DEFAULT '',
  filePath TEXT NOT NULL,
  lyricPath TEXT NOT NULL DEFAULT '',
  durationMs INTEGER NOT NULL DEFAULT 0,
  dateAdded INTEGER NOT NULL DEFAULT 0,
  lastPlayed INTEGER NOT NULL DEFAULT 0,
  playCount INTEGER NOT NULL DEFAULT 0,
  favorite INTEGER NOT NULL DEFAULT 0,
  bitrateKbps INTEGER NOT NULL DEFAULT 0,
  fileSize INTEGER NOT NULL DEFAULT 0);
CREATE UNIQUE INDEX IF NOT EXISTS tracks_path ON tracks(filePath);
CREATE TABLE IF NOT EXISTS playlists(
  id TEXT PRIMARY KEY,
  name TEXT NOT NULL DEFAULT '',
  kind INTEGER NOT NULL DEFAULT 0,
  createdAt INTEGER NOT NULL DEFAULT 0);
CREATE TABLE IF NOT EXISTS playlist_tracks(
  playlistId TEXT NOT NULL,
  position INTEGER NOT NULL,
  trackId TEXT NOT NULL,
  PRIMARY KEY(playlistId, position));
CREATE TABLE IF NOT EXISTS scanFolders(
  position INTEGER PRIMARY KEY,
  path TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS meta(
  key TEXT PRIMARY KEY,
  value TEXT NOT NULL);
)SQL";

const char* const kTrackColumns =
    "id,title,artist,album,filePath,lyricPath,durationMs,dateAdded,"
    "lastPlayed,playCount,favorite,bitrateKbps,fileSize";

bool OpenDatabase(sqlite3** dbOut, const std::string& dbPath, std::string* error) {
    const int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX;
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(dbPath.c_str(), &db, flags, nullptr) != SQLITE_OK) {
        if (error) {
            *error = db != nullptr ? sqlite3_errmsg(db) : "cannot open database";
        }
        if (db != nullptr) {
            sqlite3_close(db);
        }
        return false;
    }
    *dbOut = db;
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// identity
// ---------------------------------------------------------------------------

std::string LibraryStore::MakeTrackId(const std::string& filePath) {
    std::uint64_t hash = kFnvOffset;
    for (const char ch : filePath) {
        const unsigned char c = static_cast<unsigned char>(
            ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch);
        hash ^= static_cast<std::uint64_t>(c);
        hash *= kFnvPrime;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(hash));
    return std::string(buf);
}

std::string LibraryStore::NewId() {
    static std::mt19937_64 rng{std::random_device{}()};
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(rng()));
    return std::string(buf);
}

void LibraryStore::RebuildTrackIndex() {
    m_trackIndex.clear();
    m_trackIndex.reserve(data_.tracks.size());
    for (std::size_t i = 0; i < data_.tracks.size(); ++i) {
        m_trackIndex[data_.tracks[i].id] = i;
    }
}

// ---------------------------------------------------------------------------
// load / save
// ---------------------------------------------------------------------------

LibraryStore::~LibraryStore() {
    CloseDatabase();
}

void LibraryStore::CloseDatabase() {
    if (m_db != nullptr) {
        sqlite3_close(m_db);
        m_db = nullptr;
    }
}

bool LibraryStore::OpenAndCreateSchema(const std::string& dbPath, std::string* error) {
    sqlite3* db = nullptr;
    if (!OpenDatabase(&db, dbPath, error)) {
        return false;
    }
    m_db = db;
    if (!ExecDb(m_db, kSchemaSql, error) ||
        !ExecDb(m_db, "INSERT OR REPLACE INTO meta(key,value) VALUES('schema_version','1');", error)) {
        CloseDatabase();
        return false;
    }
    return true;
}

bool LibraryStore::OpenAndReadDatabase(const std::string& dbPath, std::string* error) {
    sqlite3* db = nullptr;
    if (!OpenDatabase(&db, dbPath, error)) {
        return false;
    }
    m_db = db;

    // Touching our own meta row doubles as a validity probe: a truncated or
    // foreign file fails the prepare (SQLITE_NOTADB) instead of corrupting.
    {
        Stmt version;
        if (!version.Prepare(m_db, "SELECT value FROM meta WHERE key='schema_version';") ||
            !version.Step()) {
            if (error) {
                *error = version ? "schema row missing" : sqlite3_errmsg(m_db);
            }
            CloseDatabase();
            return false;
        }
    }

    {
        Stmt s;
        if (!s.Prepare(m_db, ("SELECT " + std::string(kTrackColumns) +
                              " FROM tracks ORDER BY rowid;").c_str())) {
            if (error) *error = sqlite3_errmsg(m_db);
            CloseDatabase();
            return false;
        }
        while (s.Step()) {
            TrackRecord t;
            t.id = s.Text(0);
            t.title = s.Text(1);
            t.artist = s.Text(2);
            t.album = s.Text(3);
            t.filePath = s.Text(4);
            t.lyricPath = s.Text(5);
            t.durationMs = s.Int(6);
            t.dateAdded = s.Int(7);
            t.lastPlayed = s.Int(8);
            t.playCount = static_cast<int>(s.Int(9));
            t.favorite = s.Int(10) != 0;
            t.bitrateKbps = static_cast<std::uint32_t>(s.Int(11));
            t.fileSize = static_cast<std::uint64_t>(s.Int(12));
            data_.tracks.push_back(std::move(t));
        }
    }

    {
        Stmt s;
        if (!s.Prepare(m_db, "SELECT id,name,kind,createdAt FROM playlists ORDER BY rowid;")) {
            if (error) *error = sqlite3_errmsg(m_db);
            CloseDatabase();
            return false;
        }
        while (s.Step()) {
            PlaylistRecord p;
            p.id = s.Text(0);
            p.name = s.Text(1);
            p.kind = static_cast<PlaylistKind>(static_cast<int>(s.Int(2)));
            p.createdAt = s.Int(3);
            data_.playlists.push_back(std::move(p));
        }
    }

    {
        Stmt s;
        if (!s.Prepare(m_db, "SELECT playlistId,trackId FROM playlist_tracks "
                             "ORDER BY playlistId, position;")) {
            if (error) *error = sqlite3_errmsg(m_db);
            CloseDatabase();
            return false;
        }
        while (s.Step()) {
            const std::string playlistId = s.Text(0);
            const std::string trackId = s.Text(1);
            for (auto& p : data_.playlists) {
                if (p.id == playlistId) {
                    p.trackIds.push_back(trackId);
                    break;
                }
            }
        }
    }

    {
        Stmt s;
        if (!s.Prepare(m_db, "SELECT path FROM scanFolders ORDER BY position;")) {
            if (error) *error = sqlite3_errmsg(m_db);
            CloseDatabase();
            return false;
        }
        while (s.Step()) {
            data_.scanFolders.push_back(s.Text(0));
        }
    }

    RebuildTrackIndex();
    return true;
}

bool LibraryStore::ReplaceAllRows(const LibraryData& data, std::string* error) {
    if (m_db == nullptr) {
        return false;
    }
    if (!ExecDb(m_db, "BEGIN IMMEDIATE;", error)) {
        return false;
    }
    if (!ExecDb(m_db, "DELETE FROM playlist_tracks; DELETE FROM playlists; "
                      "DELETE FROM tracks; DELETE FROM scanFolders;", error)) {
        ExecDb(m_db, "ROLLBACK;", nullptr);
        return false;
    }
    for (const auto& t : data.tracks) {
        WriteTrackRow(t);
    }
    for (const auto& p : data.playlists) {
        WritePlaylistRows(p);
    }
    {
        Stmt s;
        if (!s.Prepare(m_db, "INSERT OR REPLACE INTO scanFolders(position,path) VALUES(?1,?2);")) {
            ExecDb(m_db, "ROLLBACK;", nullptr);
            if (error) *error = "scan folder insert failed";
            return false;
        }
        for (std::size_t i = 0; i < data.scanFolders.size(); ++i) {
            s.Reset();
            s.BindInt(1, static_cast<std::int64_t>(i));
            s.BindText(2, data.scanFolders[i]);
            s.Run();
        }
    }
    if (!ExecDb(m_db, ("INSERT OR REPLACE INTO meta(key,value) VALUES('dataVersion','" +
                       std::to_string(data.version) + "');").c_str(),
                nullptr) ||
        !ExecDb(m_db, "COMMIT;", error)) {
        ExecDb(m_db, "ROLLBACK;", nullptr);
        return false;
    }
    return true;
}

bool LibraryStore::Load(const std::string& dbPath, const std::string& jsonPath,
                        std::string* error) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    CloseDatabase();
    m_jsonPath = jsonPath;
    data_ = LibraryData{};
    RebuildTrackIndex();

    // 1. Existing database: one full read at startup, everything after is
    //    in-memory. This is also why a second start never re-imports.
    if (FileExists(dbPath)) {
        std::string dbError;
        if (OpenAndReadDatabase(dbPath, &dbError)) {
            return true;
        }
        // Corrupt/truncated database: set it aside, the JSON copy takes over.
        if (error) {
            *error = "database unreadable (" + dbError + ")";
        }
        const std::string aside = dbPath + ".corrupt.bak";
        std::remove(aside.c_str());
        std::rename(dbPath.c_str(), aside.c_str());
    }

    // 2. Legacy JSON: the migration source, or the fallback library after a
    //    successful migration (the original was renamed .migrated.bak).
    std::string text = ReadFile(jsonPath);
    if (text.empty()) {
        const std::string backup = jsonPath + ".migrated.bak";
        text = ReadFile(backup);
    }
    if (text.empty()) {
        // Fresh install: an empty database so write-through has somewhere to go.
        std::string openError;
        if (OpenAndCreateSchema(dbPath, &openError)) {
            return false;
        }
        if (error) {
            *error = "database unavailable (" + openError + "); staying on JSON storage";
        }
        return false;
    }

    std::string parseError;
    const auto root = json::Parse(text, &parseError);
    if (!root) {
        if (error) *error = parseError;
        return false;
    }
    LibraryData loaded = LibraryFromJson(*root);

    // 3. Migrate into SQLite. When anything fails the JSON file stays exactly
    //    where it was and the store keeps running on JSON storage.
    std::string migrateError;
    if (OpenAndCreateSchema(dbPath, &migrateError) && ReplaceAllRows(loaded, &migrateError)) {
        const std::string backup = jsonPath + ".migrated.bak";
        std::remove(backup.c_str());
        // Best effort: if the rename fails the JSON file stays in place, but
        // the database already exists, so future starts read it and never
        // re-migrate.
        std::rename(jsonPath.c_str(), backup.c_str());
        data_ = std::move(loaded);
        RebuildTrackIndex();
        return true;
    }

    if (m_db != nullptr) {
        CloseDatabase();
    }
    std::remove(dbPath.c_str()); // drop the half-written database
    if (error) {
        *error = "migration failed (" + migrateError + "); staying on the JSON library";
    }
    data_ = std::move(loaded);
    RebuildTrackIndex();
    return true;
}

bool LibraryStore::Save(std::string* error) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    if (m_db != nullptr) {
        // Tracks and playlists were already committed by their mutators; the
        // scan-folder list is the one structure callers edit directly through
        // Data(), so it is resynced here.
        Stmt del;
        if (!del.Prepare(m_db, "DELETE FROM scanFolders;") || !del.Run()) {
            if (error) *error = "scan folder reset failed";
            return false;
        }
        Stmt ins;
        if (!ins.Prepare(m_db, "INSERT OR REPLACE INTO scanFolders(position,path) VALUES(?1,?2);")) {
            if (error) *error = "scan folder insert failed";
            return false;
        }
        for (std::size_t i = 0; i < data_.scanFolders.size(); ++i) {
            ins.Reset();
            ins.BindInt(1, static_cast<std::int64_t>(i));
            ins.BindText(2, data_.scanFolders[i]);
            ins.Run();
        }
        return true;
    }

    // JSON fallback mode: whole-file write, exactly the old behavior.
    if (m_jsonPath.empty()) {
        if (error) *error = "no storage path configured";
        return false;
    }
    json::Array folders;
    for (const auto& f : data_.scanFolders) folders.push_back(json::Value(f));

    json::Array tracks;
    tracks.reserve(data_.tracks.size());
    for (const auto& t : data_.tracks) tracks.push_back(ToJson(t));

    json::Array playlists;
    playlists.reserve(data_.playlists.size());
    for (const auto& p : data_.playlists) playlists.push_back(ToJson(p));

    json::Object root;
    root["version"] = json::Value(data_.version);
    root["scanFolders"] = json::Value(std::move(folders));
    root["tracks"] = json::Value(std::move(tracks));
    root["playlists"] = json::Value(std::move(playlists));

    if (!WriteFileAtomic(m_jsonPath, json::Serialize(json::Value(std::move(root)), true))) {
        if (error) *error = "failed to write library file";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// write-through helpers
// ---------------------------------------------------------------------------

void LibraryStore::WriteTrackRow(const TrackRecord& t) {
    if (m_db == nullptr) {
        return;
    }
    Stmt s;
    if (!s.Prepare(m_db, ("INSERT OR REPLACE INTO tracks(" +
                          std::string(kTrackColumns) +
                          ") VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13);").c_str())) {
        return;
    }
    s.BindText(1, t.id);
    s.BindText(2, t.title);
    s.BindText(3, t.artist);
    s.BindText(4, t.album);
    s.BindText(5, t.filePath);
    s.BindText(6, t.lyricPath);
    s.BindInt(7, t.durationMs);
    s.BindInt(8, t.dateAdded);
    s.BindInt(9, t.lastPlayed);
    s.BindInt(10, t.playCount);
    s.BindInt(11, t.favorite ? 1 : 0);
    s.BindInt(12, static_cast<std::int64_t>(t.bitrateKbps));
    s.BindInt(13, static_cast<std::int64_t>(t.fileSize));
    s.Run();
}

void LibraryStore::DeleteTrackRow(const std::string& id) {
    if (m_db == nullptr) {
        return;
    }
    Stmt s;
    if (!s.Prepare(m_db, "DELETE FROM tracks WHERE id=?1;")) {
        return;
    }
    s.BindText(1, id);
    s.Run();
}

void LibraryStore::DeleteTrackReferences(const std::string& id) {
    if (m_db == nullptr) {
        return;
    }
    Stmt s;
    if (!s.Prepare(m_db, "DELETE FROM playlist_tracks WHERE trackId=?1;")) {
        return;
    }
    s.BindText(1, id);
    s.Run();
}

void LibraryStore::WritePlaylistRows(const PlaylistRecord& p) {
    if (m_db == nullptr) {
        return;
    }
    {
        Stmt s;
        if (!s.Prepare(m_db, "INSERT OR REPLACE INTO playlists(id,name,kind,createdAt) "
                             "VALUES(?1,?2,?3,?4);")) {
            return;
        }
        s.BindText(1, p.id);
        s.BindText(2, p.name);
        s.BindInt(3, static_cast<std::int64_t>(p.kind));
        s.BindInt(4, p.createdAt);
        s.Run();
    }
    {
        Stmt del;
        if (!del.Prepare(m_db, "DELETE FROM playlist_tracks WHERE playlistId=?1;")) {
            return;
        }
        del.BindText(1, p.id);
        del.Run();
    }
    Stmt ins;
    if (!ins.Prepare(m_db, "INSERT OR REPLACE INTO playlist_tracks(playlistId,position,trackId) "
                           "VALUES(?1,?2,?3);")) {
        return;
    }
    for (std::size_t i = 0; i < p.trackIds.size(); ++i) {
        ins.Reset();
        ins.BindText(1, p.id);
        ins.BindInt(2, static_cast<std::int64_t>(i));
        ins.BindText(3, p.trackIds[i]);
        ins.Run();
    }
}

void LibraryStore::DeletePlaylistRows(const std::string& id) {
    if (m_db == nullptr) {
        return;
    }
    {
        Stmt s;
        if (!s.Prepare(m_db, "DELETE FROM playlist_tracks WHERE playlistId=?1;")) {
            return;
        }
        s.BindText(1, id);
        s.Run();
    }
    Stmt s;
    if (!s.Prepare(m_db, "DELETE FROM playlists WHERE id=?1;")) {
        return;
    }
    s.BindText(1, id);
    s.Run();
}

// ---------------------------------------------------------------------------
// tracks
// ---------------------------------------------------------------------------

TrackRecord* LibraryStore::FindTrack(const std::string& id) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    const auto indexed = m_trackIndex.find(id);
    if (indexed != m_trackIndex.end() && indexed->second < data_.tracks.size() &&
        data_.tracks[indexed->second].id == id) {
        return &data_.tracks[indexed->second];
    }

    const auto it = std::find_if(data_.tracks.begin(), data_.tracks.end(),
                                 [&](const TrackRecord& t) { return t.id == id; });
    if (it == data_.tracks.end()) {
        return nullptr;
    }
    m_trackIndex[id] = static_cast<std::size_t>(std::distance(data_.tracks.begin(), it));
    return &(*it);
}

const TrackRecord* LibraryStore::FindTrack(const std::string& id) const {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    const auto indexed = m_trackIndex.find(id);
    if (indexed != m_trackIndex.end() && indexed->second < data_.tracks.size() &&
        data_.tracks[indexed->second].id == id) {
        return &data_.tracks[indexed->second];
    }

    const auto it = std::find_if(data_.tracks.begin(), data_.tracks.end(),
                                 [&](const TrackRecord& t) { return t.id == id; });
    return it == data_.tracks.end() ? nullptr : &(*it);
}

TrackRecord* LibraryStore::FindTrackByPath(const std::string& path) {
    const std::string id = MakeTrackId(path);
    return FindTrack(id);
}

void LibraryStore::UpsertTrack(const TrackRecord& track) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    if (TrackRecord* existing = FindTrack(track.id)) {
        // Preserve user state that a rescan must not clobber.
        const bool favorite = existing->favorite;
        const int playCount = existing->playCount;
        const std::int64_t lastPlayed = existing->lastPlayed;
        const std::int64_t dateAdded = existing->dateAdded != 0 ? existing->dateAdded : track.dateAdded;

        *existing = track;
        existing->favorite = favorite;
        existing->playCount = playCount;
        existing->lastPlayed = lastPlayed;
        existing->dateAdded = dateAdded;
        WriteTrackRow(*existing);
        return;
    }
    data_.tracks.push_back(track);
    m_trackIndex[track.id] = data_.tracks.size() - 1;
    WriteTrackRow(data_.tracks.back());
}

void LibraryStore::RemoveTrack(const std::string& id) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    TrackRecord* existing = FindTrack(id);
    if (existing == nullptr) {
        return;
    }
    const auto position = m_trackIndex.at(id);
    data_.tracks.erase(data_.tracks.begin() + static_cast<std::ptrdiff_t>(position));
    RebuildTrackIndex();
    for (auto& p : data_.playlists) {
        p.trackIds.erase(std::remove(p.trackIds.begin(), p.trackIds.end(), id), p.trackIds.end());
    }
    DeleteTrackRow(id);
    DeleteTrackReferences(id);
}

bool LibraryStore::SetFavorite(const std::string& id, bool value) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    TrackRecord* t = FindTrack(id);
    if (t == nullptr) {
        return false;
    }
    t->favorite = value;
    WriteTrackRow(*t);

    PlaylistRecord& favorites = EnsureBuiltin(PlaylistKind::Favorites, "我喜欢的音乐");
    if (value) {
        AddToPlaylist(favorites.id, id);
    } else {
        RemoveFromPlaylist(favorites.id, id);
    }
    return true;
}

bool LibraryStore::ToggleFavorite(const std::string& id) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    const TrackRecord* t = FindTrack(id);
    if (t == nullptr) {
        return false;
    }
    return SetFavorite(id, !t->favorite);
}

void LibraryStore::MarkPlayed(const std::string& id, std::int64_t whenMs) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    if (TrackRecord* t = FindTrack(id)) {
        t->playCount += 1;
        t->lastPlayed = whenMs;
        WriteTrackRow(*t);
    }

    PlaylistRecord& recent = EnsureBuiltin(PlaylistKind::Recent, "最近播放");
    RemoveFromPlaylist(recent.id, id);
    recent.trackIds.insert(recent.trackIds.begin(), id);
    constexpr std::size_t kRecentLimit = 200;
    if (recent.trackIds.size() > kRecentLimit) {
        recent.trackIds.resize(kRecentLimit);
    }
    WritePlaylistRows(recent);
}

// ---------------------------------------------------------------------------
// playlists
// ---------------------------------------------------------------------------

PlaylistRecord& LibraryStore::EnsureBuiltin(PlaylistKind kind, const std::string& name) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    const auto it = std::find_if(data_.playlists.begin(), data_.playlists.end(),
                                 [&](const PlaylistRecord& p) { return p.kind == kind; });
    if (it != data_.playlists.end()) {
        if (!name.empty() && it->name != name) {
            it->name = name;
            WritePlaylistRows(*it);
        }
        return *it;
    }

    PlaylistRecord p;
    p.id = "builtin:" + std::to_string(static_cast<int>(kind));
    p.name = name;
    p.kind = kind;
    p.createdAt = NowMs();
    data_.playlists.push_back(std::move(p));
    WritePlaylistRows(data_.playlists.back());
    return data_.playlists.back();
}

PlaylistRecord& LibraryStore::CreatePlaylist(const std::string& name) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    PlaylistRecord p;
    p.id = "pl:" + NewId();
    p.name = name.empty() ? "新建歌单" : name;
    p.kind = PlaylistKind::User;
    p.createdAt = NowMs();
    data_.playlists.push_back(std::move(p));
    WritePlaylistRows(data_.playlists.back());
    return data_.playlists.back();
}

bool LibraryStore::DeletePlaylist(const std::string& id) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    const auto it = std::find_if(data_.playlists.begin(), data_.playlists.end(),
                                 [&](const PlaylistRecord& p) { return p.id == id; });
    if (it == data_.playlists.end() || it->kind != PlaylistKind::User) {
        return false; // built-ins cannot be deleted
    }
    data_.playlists.erase(it);
    DeletePlaylistRows(id);
    return true;
}

bool LibraryStore::RenamePlaylist(const std::string& id, const std::string& name) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    PlaylistRecord* p = FindPlaylist(id);
    if (p == nullptr || name.empty()) {
        return false;
    }
    p->name = name;
    WritePlaylistRows(*p);
    return true;
}

bool LibraryStore::AddToPlaylist(const std::string& playlistId, const std::string& trackId) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    PlaylistRecord* p = FindPlaylist(playlistId);
    if (p == nullptr) {
        return false;
    }
    if (std::find(p->trackIds.begin(), p->trackIds.end(), trackId) != p->trackIds.end()) {
        return false;
    }
    p->trackIds.push_back(trackId);
    WritePlaylistRows(*p);
    return true;
}

bool LibraryStore::RemoveFromPlaylist(const std::string& playlistId, const std::string& trackId) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    PlaylistRecord* p = FindPlaylist(playlistId);
    if (p == nullptr) {
        return false;
    }
    const auto it = std::remove(p->trackIds.begin(), p->trackIds.end(), trackId);
    if (it == p->trackIds.end()) {
        return false;
    }
    p->trackIds.erase(it, p->trackIds.end());
    WritePlaylistRows(*p);
    return true;
}

bool LibraryStore::MoveInPlaylist(const std::string& playlistId, std::size_t from, std::size_t to) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    PlaylistRecord* p = FindPlaylist(playlistId);
    if (p == nullptr || from >= p->trackIds.size() || to >= p->trackIds.size() || from == to) {
        return false;
    }
    const std::string id = p->trackIds[from];
    p->trackIds.erase(p->trackIds.begin() + static_cast<std::ptrdiff_t>(from));
    p->trackIds.insert(p->trackIds.begin() + static_cast<std::ptrdiff_t>(to), id);
    WritePlaylistRows(*p);
    return true;
}

PlaylistRecord* LibraryStore::FindPlaylist(const std::string& id) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    const auto it = std::find_if(data_.playlists.begin(), data_.playlists.end(),
                                 [&](const PlaylistRecord& p) { return p.id == id; });
    return it == data_.playlists.end() ? nullptr : &(*it);
}

const PlaylistRecord* LibraryStore::FindPlaylist(const std::string& id) const {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    const auto it = std::find_if(data_.playlists.begin(), data_.playlists.end(),
                                 [&](const PlaylistRecord& p) { return p.id == id; });
    return it == data_.playlists.end() ? nullptr : &(*it);
}

std::vector<const TrackRecord*> LibraryStore::TopPlayed(std::size_t count) const {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    std::vector<const TrackRecord*> all;
    all.reserve(data_.tracks.size());
    for (const auto& t : data_.tracks) {
        if (t.playCount > 0) {
            all.push_back(&t);
        }
    }
    std::sort(all.begin(), all.end(), [](const TrackRecord* a, const TrackRecord* b) {
        if (a->playCount != b->playCount) return a->playCount > b->playCount;
        return a->lastPlayed > b->lastPlayed;
    });
    if (all.size() > count) {
        all.resize(count);
    }
    return all;
}

std::vector<const TrackRecord*> LibraryStore::RecentlyAdded(std::size_t count) const {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    std::vector<const TrackRecord*> all;
    all.reserve(data_.tracks.size());
    for (const auto& t : data_.tracks) {
        all.push_back(&t);
    }
    std::sort(all.begin(), all.end(), [](const TrackRecord* a, const TrackRecord* b) {
        return a->dateAdded > b->dateAdded;
    });
    if (all.size() > count) {
        all.resize(count);
    }
    return all;
}

} // namespace wm::core
