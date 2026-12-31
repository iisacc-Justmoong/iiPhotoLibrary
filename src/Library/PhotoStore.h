#pragma once
#include "PhotoLibrary.h"
#include <atomic>
#include <map>
#include <set>
#include <optional>
#include <mutex>
#include <SocietyDrive.h>

namespace iiPhotoLibrary {
// Serialized by the caller's photo worker, with a process lock for GUI/daemon
// handoff. Only validated IDs and resource indices are accepted from peers.
class IIPHOTOLIBRARY_EXPORT PhotoStore final {
public:
    PhotoStore(std::string container, std::shared_ptr<PhotoLibrary> library);
    using GalleryProgress = std::function<void(const ii::json::Array &, bool reset)>;
    bool open(const GalleryProgress &published = {});
    using Progress = std::function<void(const ii::json::Object &)>;
    bool refresh(const Progress &progress = {}, const GalleryProgress &galleryProgress = {});
    // Explicitly read the permitted native library into this container. Ordinary
    // refresh never enumerates the native library or imports/trashes its assets.
    bool importLibrary(const Progress &progress = {}, const GalleryProgress &galleryProgress = {});
    ii::json::Array gallery();
    // Only the viewport mailbox is shared with the GUI; disk state stays on the worker.
    void prioritize(const std::vector<std::string> &keys);
    ii::json::Array catalog();
    bool hasOriginal(const std::string &id);
    bool prepare(const std::string &id);
    bool consume(const std::string &id);
    bool trash(const std::string &id);
    bool addFiles(const std::vector<std::string> &paths);
    ii::json::Object command(const ii::json::Object &request);
    std::string resourcePath(const std::string &id, int index) const;
    std::string previewPath(const std::string &id) const;
    std::string originalForViewing(const std::string &id);
    std::vector<std::string> originalsForSharing(const std::string &id);
    bool duplicate(const std::string &id);
    std::string errorString() const { return m_error; }
    std::string containerId() const;
    void requestCancellation() { m_cancelled = true; }
    // Cancellation is irrevocable locally even if a platform adapter throws.
    // This path is also used by owner destruction and may not unwind.
    void cancel() noexcept {
        requestCancellation();
        try { if (m_library) m_library->cancel(); } catch (...) { /* Already retired locally. */ }
    }
    bool cancelled() const { return m_cancelled; }
    void releaseExports();
    static bool validRecord(const ii::json::Object &record);
    static std::string digestFile(const std::string &path, std::string *error = nullptr,
                              const std::function<bool()> &cancelled = {});
    static constexpr std::int64_t ChunkBytes = 256 * 1024;
private:
    bool intact();
    bool fail(const std::string &error);
    bool load();
    bool save();
    bool saveReference(const std::string &id, const ii::json::Object &reference);
    bool writeRecord(const ii::json::Object &record, const std::string &path = {});
    bool remember(const Asset &asset, const std::string &id, const ii::json::Object &record);
    bool importLooseFiles();
    bool refreshContents(bool includeLibrary, const Progress &progress, const GalleryProgress &galleryProgress);
    bool refreshImpl(const Progress &progress, const GalleryProgress &galleryProgress, std::optional<Snapshot> initialSnapshot);
    bool indexGallery(const Snapshot &snapshot, const GalleryProgress &progress);
    ii::json::Object galleryRow(const std::string &key);
    bool saveGallery(const std::string &key, const ii::json::Object &entry);
    bool saveGalleryCatalog(const ii::json::Array &rows);
    ii::json::Array loadGalleryCatalog();
    std::string galleryPreview(const std::string &key) const;
    void pruneExports();
    std::set<std::string> containerOwnedOriginals() const;
    void releasePhoto(const std::string &id);
    bool consumeImpl(const std::string &id);
    ii::json::Object readRecord(const std::string &id) const;
    bool cacheValid(const ii::json::Object &resource) const;
    std::string hashResource(const std::string &path, std::string *error = nullptr) const;
    std::string cachePath(const std::string &hash) const;
    std::string m_root, m_private, m_photos, m_error;
    std::optional<iiSocietyContainer::SocietyDrive> m_drive;
    std::shared_ptr<PhotoLibrary> m_library;
    ii::json::Object m_local;
    std::map<std::string, ii::json::Object> m_gallery;
    std::map<std::string, std::string> m_galleryAliases;
    std::mutex m_priorityMutex;
    std::vector<std::string> m_visibleKeys;
    std::map<std::string, ii::json::Object> m_references;
    std::map<std::string, std::string> m_paths;
    std::map<std::string, std::map<std::string, std::int64_t>> m_leases;
    std::atomic_bool m_cancelled{false};
};
}
