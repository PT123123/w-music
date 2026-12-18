#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

struct sqlite3;

namespace wm::core {

enum class PlaylistKind : int {
    User = 0,     // regular user playlist
    Favorites = 1, // built-in "My Favorites"
    Recent = 2,    // built-in "Recently Played"
};

struct TrackRecord {
    std::string id;
    std::string title;
    std::string artist;
    std::string album;
    std::string filePath;
    std::string lyricPath;
    std::int64_t durationMs = 0;
    std::int64_t dateAdded = 0;
    std::int64_t lastPlayed = 0;
    int playCount = 0;
    bool favorite = false;
    std::uint32_t bitrateKbps = 0;
    std::uint64_t fileSize = 0;
};

struct PlaylistRecord {
    std::string id;
    std::string name;
    PlaylistKind kind = PlaylistKind::User;
    std::vector<std::string> trackIds;
    std::int64_t createdAt = 0;
};

struct LibraryData {
    int version = 1;
    std::vector<TrackRecord> tracks;
    std::vector<PlaylistRecord> playlists;
    /// Folders the user chose, as absolute paths -- never a permission token, so
    /// the store reads the same after a reinstall or a moved build folder.
    std::vector<std::string> scanFolders;
};

/// The music library: tracks, playlists, persistence.
///
/// Storage is a SQLite database (%LOCALAPPDATA%/w-music/library.db). The whole
/// library is mirrored in memory -- one read pass at startup, every query after
/// that never touches disk. Mutations are write-through: each track/playlist
/// change commits its rows immediately, so Save() only resyncs the small
/// scan-folder table (the one list callers mutate directly through Data()).
///
/// The first start after upgrading migrates the legacy single-file JSON library
/// (library.json) into the database and renames it to library.json.migrated.bak
/// as the rollback copy. When the database is unusable the store falls back to
/// loading and rewriting that JSON copy, so an old library always stays alive.
class LibraryStore {
public:
    LibraryStore() = default;
    ~LibraryStore();
    LibraryStore(const LibraryStore&) = delete;
    LibraryStore& operator=(const LibraryStore&) = delete;

    /// Opens the database at |dbPath|, creating it when missing. When the
    /// database does not exist yet but the legacy JSON library at |jsonPath|
    /// does, migrates the JSON into the database and renames the JSON file to
    /// |jsonPath| + ".migrated.bak". Returns true when data was loaded, false
    /// on a fresh install; |error| says why when a real failure happened.
    /// A database that fails to open is set aside as <dbPath>.corrupt.bak and
    /// the JSON copy (the migrated backup when present) takes over.
    bool Load(const std::string& dbPath, const std::string& jsonPath, std::string* error = nullptr);

    /// Persists what write-through cannot cover: the scan-folder list. In JSON
    /// fallback mode this rewrites the whole legacy JSON file instead.
    bool Save(std::string* error = nullptr);

    LibraryData& Data() noexcept { return data_; }
    const LibraryData& Data() const noexcept { return data_; }

    // ---- tracks ----
    /// Stable id derived from the file path (FNV-1a 64 over lowercased path).
    static std::string MakeTrackId(const std::string& filePath);

    TrackRecord* FindTrack(const std::string& id);
    const TrackRecord* FindTrack(const std::string& id) const;
    TrackRecord* FindTrackByPath(const std::string& path);
    /// Insert or merge; statistics (playCount, favorite) survive re-scans.
    void UpsertTrack(const TrackRecord& track);
    void RemoveTrack(const std::string& id);
    bool ToggleFavorite(const std::string& id);
    bool SetFavorite(const std::string& id, bool value);
    void MarkPlayed(const std::string& id, std::int64_t whenMs);

    // ---- playlists ----
    PlaylistRecord& EnsureBuiltin(PlaylistKind kind, const std::string& name);
    PlaylistRecord& CreatePlaylist(const std::string& name);
    bool DeletePlaylist(const std::string& id);
    bool RenamePlaylist(const std::string& id, const std::string& name);
    bool AddToPlaylist(const std::string& playlistId, const std::string& trackId);
    bool RemoveFromPlaylist(const std::string& playlistId, const std::string& trackId);
    bool MoveInPlaylist(const std::string& playlistId, std::size_t from, std::size_t to);
    PlaylistRecord* FindPlaylist(const std::string& id);
    const PlaylistRecord* FindPlaylist(const std::string& id) const;

    /// Tracks sorted by play count (desc) then last played — used by Discover.
    std::vector<const TrackRecord*> TopPlayed(std::size_t count) const;
    std::vector<const TrackRecord*> RecentlyAdded(std::size_t count) const;

private:
    static std::string NewId();
    void RebuildTrackIndex();

    // ---- SQLite helpers; every caller holds m_mutex ----
    bool OpenAndCreateSchema(const std::string& dbPath, std::string* error);
    bool OpenAndReadDatabase(const std::string& dbPath, std::string* error);
    bool ReplaceAllRows(const LibraryData& data, std::string* error);
    void WriteTrackRow(const TrackRecord& track);
    void DeleteTrackRow(const std::string& id);
    void DeleteTrackReferences(const std::string& id);
    /// Upserts the playlist header and rewrites its rows positionally.
    void WritePlaylistRows(const PlaylistRecord& playlist);
    void DeletePlaylistRows(const std::string& id);
    void CloseDatabase();

    LibraryData data_;
    std::unordered_map<std::string, std::size_t> m_trackIndex;

    sqlite3* m_db = nullptr;      // null while running in JSON fallback mode
    std::string m_jsonPath;       // migration source / JSON fallback target
    /// Scan batches upsert from worker threads while the UI thread toggles
    /// favorites; library mutations are small so a plain lock is plenty.
    mutable std::recursive_mutex m_mutex;
};

} // namespace wm::core
