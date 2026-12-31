#include "PhotoStore.h"
#include <FileOperations.h>
#include <FileDigest.h>
#include <iiFileProviderCompatibility.h>
#include <iiFileProviderNativeDevice.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiSDKCore/Core/Time/Utc.h>
#include <iiVisualCodec/ImageCodec.h>
#include <algorithm>
#include <chrono>
#include <deque>
#include <limits>
#include <random>

namespace iiPhotoLibrary {
namespace {
namespace provider=iiFileProvider::native;
namespace io=iiFileProvider::fsio;
namespace fs=std::filesystem;
using ii::json::Array;
using ii::json::Object;
using ii::json::Item;
using std::string;

/// Local and wire identifiers remain lowercase SHA-256 hex. Never treat a
/// client-provided string as a filename until this predicate succeeds.
bool hex(std::string_view s) {
    return s.size()==64 && std::ranges::all_of(s,[](char c){
        return (c>='a'&&c<='f') || (c>='0'&&c<='9');
    });
}
string hash(std::string_view bytes) { return provider::sha256(bytes); }
string uniqueId() { std::random_device entropy; return ii::core::uuid_v4(entropy); }
std::int64_t nowMillis() { return ii::core::unix_millis(std::chrono::system_clock::now()); }
template<class Map>
typename Map::mapped_type lookup(const Map& values,const typename Map::key_type& key,
                                 typename Map::mapped_type fallback={}) {
    const auto it=values.find(key);
    return it==values.end()?std::move(fallback):it->second;
}
/// Copy keys before removing aliases during reconciliation.
template<class Map>
std::vector<string> keysOf(const Map& values) {
    std::vector<string> result;
    result.reserve(values.size());
    for(const auto& [key,value]:values) result.push_back(key);
    return result;
}
bool ordinary(const string& path,bool directory=false) {
    return !path.empty() && io::ordinary(io::path(path),directory);
}
bool confined(const string& root,const string& path) {
    return io::confined(io::path(root),io::path(path));
}
bool exists(const string& path) {
    std::error_code ec;
    return !path.empty() && fs::exists(fs::symlink_status(io::path(path),ec));
}
bool mkdirs(const string& path) {
    try {
        provider::File::createDirectories(io::path(path));
        return ordinary(path,true);
    } catch(const std::exception&) { return false; }
}
bool prepareParent(const string& root,const string& path) {
    return confined(root,path) && mkdirs(io::text(io::path(path).parent_path())) && confined(root,path);
}
bool removeFile(const string& path) {
    try { return ordinary(path) && provider::File::remove(io::path(path)); }
    catch(const std::exception&) { return false; }
}
bool copy(const string& from,const string& to) { return io::copyFile(io::path(from),io::path(to)); }
bool publish(const string& from,const string& to) {
    return ordinary(from) && provider::publishFile(io::path(from),io::path(to),true).succeeded;
}
string leaf(const string& path) { return io::text(io::path(path).filename()); }
std::int64_t fileSize(const string& path) {
    std::error_code ec;
    const auto n=fs::file_size(io::path(path),ec);
    return ec || n>INT64_MAX?-1:std::int64_t(n);
}
std::int64_t modified(const string& path) {
    std::error_code ec;
    auto stamp=fs::last_write_time(io::path(path),ec);
    if(ec) return 0;
    using Clock=fs::file_time_type::clock;
    return ii::core::unix_millis(Clock::to_sys(stamp));
}
std::int64_t freeBytes(const string& root) {
    std::error_code ec;
    auto free=fs::space(io::path(root),ec).available;
    return ec || free>INT64_MAX?0:std::int64_t(free);
}
/// Never infer an empty library from a failed scan or redirected descendant.
bool hasNoFiles(const string& root,const string& directory) {
    if(!exists(directory)) return true;
    if(!ordinary(directory,true)) return false;
    std::error_code ec;
    for(fs::recursive_directory_iterator it(io::path(directory),ec),end;!ec && it!=end;it.increment(ec)) {
        if(!confined(root,io::text(it->path())) || !io::ordinary(it->path(),true)) return false;
    }
    return !ec;
}
/// Do not follow directory links. Each record is revalidated under its
/// declared root immediately before opening it.
std::vector<string> scanFiles(const string& directory,bool recursive=false,std::string_view suffix={}) {
    std::vector<string> result;
    if(!ordinary(directory,true)) return result;
    std::error_code ec;
    for(fs::recursive_directory_iterator it(io::path(directory),ec),end;!ec && it!=end;it.increment(ec)) {
        if(!recursive || !io::ordinary(it->path(),true)) it.disable_recursion_pending();
        if(io::ordinary(it->path()) && io::text(it->path()).ends_with(suffix))
            result.push_back(io::text(it->path()));
    }
    if(ec) throw fs::filesystem_error("Could not enumerate photo records",io::path(directory),ec);
    std::ranges::sort(result);
    return result;
}
/// Both background and foreground writers use the provider's process lock.
/// Any acquisition failure is reported to the worker without a partial write.
std::unique_ptr<provider::FileWriteLock> acquire(const string& file) {
    try { return std::make_unique<provider::FileWriteLock>(io::path(file)); }
    catch(const std::exception&) { return {}; }
}
ii::json::Limits catalogLimits(std::size_t maximum) {
    ii::json::Limits limits;
    limits.input_bytes=limits.output_bytes=maximum;
    limits.items=2'500'000;
    return limits;
}
string json(const Object& value) { return ii::json::serialize(value,catalogLimits(128*1024*1024)); }
bool writeJson(const string& root,const string& path,const Object& value) {
    if(!prepareParent(root,path)) return false;
    try { provider::File::write(io::path(path),json(value)); return true; }
    catch(const std::exception&) { return false; }
}
Object readJson(const string& path,std::size_t maximum=256*1024) {
    if(!ordinary(path)) return {};
    try {
        auto parsed=ii::json::read_document(provider::File::read(io::path(path),maximum),catalogLimits(maximum));
        return parsed?parsed->object():Object{};
    } catch(const std::exception&) { return {}; }
}
/// Schema v1 identity hashes resource roles and exact content digests in
/// native order. Device-specific tokens never participate.
string contentId(const Array& resources) {
    string bytes="society-photo-v1\n";
    for(const auto& r:resources) bytes+=r.field("role").text()+':'+r.field("hash").text()+'\n';
    return hash(bytes);
}
/// The same leaf rules apply to explicit OS exports and loose file imports.
string safeName(const string& name) {
    auto safe=importedResourceName("",0,name).substr(std::string_view("Society--0-").size());
    return safe=="." || safe==".."?"photo":safe;
}
/// Only the final generated leaf is retained when caching gallery metadata.
string fileUrl(const string& file) {
    string result=file.starts_with('/')?"file://":"file:///";
    for(unsigned char c:file) {
        if((c>='a'&&c<='z') || (c>='A'&&c<='Z') || (c>='0'&&c<='9') ||
           std::string_view("/-._~:").contains(char(c))) result+=char(c);
        else { result+='%'; result+="0123456789ABCDEF"[c>>4]; result+="0123456789ABCDEF"[c&15]; }
    }
    return result;
}
/// Classify binary content rather than a filename. Delegating raster probes
/// to the native codec prevents invoking document renderers or GUI plugins.
std::string mediaType(const string& file) {
    try {
        auto input=provider::File::openRead(io::path(file));
        auto data=input->read(std::min<std::uint64_t>(input->size(),65536));
        std::string_view bytes(data);
        if(bytes.size()>12 && bytes.substr(4,4)=="ftyp") {
            auto brand=bytes.substr(8,4);
            return brand=="heic" || brand=="heix" || brand=="mif1" || brand=="avif"?"image/heif":"video/mp4";
        }
        if(bytes.starts_with("\x1a\x45\xdf\xa3") || (bytes.starts_with("RIFF") && bytes.size()>=12 && bytes.substr(8,4)=="AVI ")) return "video/other";
        if(ii::image::inspect({reinterpret_cast<const std::uint8_t*>(data.data()),data.size()})) return "image/raster";
    } catch(const std::exception&) {}
    return {};
}
/// Preview bytes are untrusted even when the filename ends in .jpg.
bool previewReadable(const string& file) {
    if(!ordinary(file)) return false;
    try {
        auto data=provider::File::read(io::path(file),16*1024*1024);
        return bool(ii::image::inspect({reinterpret_cast<const std::uint8_t*>(data.data()),data.size()}));
    } catch(const std::exception&) { return false; }
}
/// Preserve the full aspect ratio. The decoder normalizes orientation and
/// enforces input and pixel limits before this bounded RGB allocation.
bool writePreview(const string& file,const string& preview) {
    try {
        auto data=provider::File::read(io::path(file),64*1024*1024);
        auto image=ii::image::decode({reinterpret_cast<const std::uint8_t*>(data.data()),data.size()});
        if(!image || !image->width || !image->height) return false;
        const auto scale=std::max({1024u,image->width,image->height});
        const auto w=std::max(1u,image->width*1024/scale),h=std::max(1u,image->height*1024/scale);
        std::vector<std::uint8_t> rgb(std::size_t(w)*h*3);
        for(unsigned y=0;y<h;++y) for(unsigned x=0;x<w;++x) {
            auto offset=4*(std::size_t(y*image->height/h)*image->width+x*image->width/w);
            const auto alpha=image->rgba[offset+3];
            for(unsigned channel=0;channel<3;++channel)
                rgb[3*(y*w+x)+channel]=std::uint8_t((image->rgba[offset+channel]*alpha+255*(255-alpha)+127)/255);
        }
        auto jpeg=ii::image::encode_jpeg({w,h,ii::image::PixelFormat::rgb8,w*3,rgb},85);
        if(!jpeg) return false;
        provider::File::write(io::path(preview),std::as_bytes(std::span(*jpeg)));
        return true;
    } catch(const std::exception&) { return false; }
}
}

PhotoStore::PhotoStore(std::string root, std::shared_ptr<PhotoLibrary> library)
    : m_root(std::move(root)), m_library(std::move(library)) {}
bool PhotoStore::fail(const std::string &error) { m_error = error; return false; }
std::string PhotoStore::containerId() const { return m_drive ? m_drive->identifier : std::string(); }
bool PhotoStore::open(const GalleryProgress &published) {
    if(!m_library) return fail("No photo source was supplied.");
    auto drive=iiSocietyContainer::SocietyDrive::open(io::path(m_root));
    if(!drive) return fail(drive.error());
    m_drive=std::move(*drive);
    if (!m_drive || !m_drive->isReady()) return fail("The Society container is not ready.");
    m_photos = io::text(m_drive->sectionPath(iiSocietyContainer::StoreSection::Photos));
    m_private = m_root + "/.society-photos/" + m_drive->identifier;
    if (!confined(m_root, m_private) || !confined(m_root, m_photos)) return fail("The photo storage location was redirected.");
    if (!intact()) return false;
    if (published) published(loadGalleryCatalog(), true);
    return load();
}
bool PhotoStore::intact() {
    if (m_cancelled || !m_drive || !m_drive->isReady()) return fail("The photo session ended or the container changed.");
    for (const auto &path : {m_private, m_private + "/index.json", m_private + "/gallery-catalog.json", m_private + "/operation.lock", m_private + "/gallery", m_private + "/references", m_private + "/originals", m_private + "/incoming", m_photos, m_photos + "/.previews"})
        if (!confined(m_root, path)) return fail("The photo storage location was redirected.");
    return true;
}
bool PhotoStore::load() {
    if (!intact()) return false;
    const auto path = m_private + "/index.json";
    if (exists(path)) {
        m_local = readJson(path);
        if (m_local.field("schema") != 1 || m_local.field("container") != containerId()) return fail("The local photo index is invalid.");
    } else m_local = {{"schema", 1}, {"container", containerId()}};
    m_references.clear();
    for (const auto& file:scanFiles(m_private+"/references",false,".json")) {
        if (m_cancelled) return fail("The photo session ended.");
        const auto id=io::text(io::path(file).stem());
        if (!hex(id) || !confined(m_root, file)) return fail("A local photo reference is invalid.");
        const auto reference = readJson(file);
        if (reference.field("identifier").text().empty()) return fail("A local photo reference could not be read.");
        m_references[id] = reference;
    }
    // Migrate early single-file indexes without discarding the original index
    // until every native reference has been committed individually.
    const auto legacy = m_local.field("assets").object();
    for (auto i = legacy.begin(); i != legacy.end(); ++i)
        if (!m_references.contains(i->first) && !saveReference(i->first, i->second.object())) return false;
    if (!legacy.empty()) { m_local.erase("assets"); if (!save()) return false; }
    m_gallery.clear();
    for(const auto& file:scanFiles(m_private+"/gallery",false,".json")) {
        if (m_cancelled) return false;
        const auto key=io::text(io::path(file).stem());
        if (!hex(key) || !confined(m_root, file)) return fail("The gallery index was redirected.");
        const auto entry = readJson(file);
        if (entry.field("schema") != 1 || entry.field("container") != containerId()
            || hash(entry.field("identifier").text()) != key) continue;
        m_gallery[key] = entry;
    }
    m_galleryAliases.clear();
    for (auto it = m_references.begin(); it != m_references.end(); ++it)
        m_galleryAliases[hash(it->second.field("identifier").text())] = it->first;
    catalog(); return m_error.empty();
}
bool PhotoStore::save() {
    return intact() && (readJson(m_private + "/index.json") == m_local
        || writeJson(m_root, m_private + "/index.json", m_local) || fail("Could not save the local photo index."));
}
bool PhotoStore::saveReference(const std::string &id, const ii::json::Object &reference) {
    if (!intact() || !hex(id)) return false;
    const auto path = m_private + "/references/" + id + ".json";
    if (!confined(m_root, path)) return fail("The local photo reference was redirected.");
    if (lookup(m_references,id) != reference && !writeJson(m_root, path, reference)) return fail("Could not save the local photo reference.");
    m_references[id] = reference; return true;
}
std::string PhotoStore::digestFile(const std::string &path,std::string *error,
                              const std::function<bool()> &cancelled) {
    try {
        if (ordinary(path)) return provider::sha256FileChecked(io::path(path),cancelled);
    } catch(const std::exception& e) { if(error) *error=e.what(); return {}; }
    if(error) *error="Could not read the original resource.";
    return {};
}
std::string PhotoStore::hashResource(const std::string &path, std::string *error) const {
    return digestFile(path, error, [this] { return m_cancelled.load(); });
}
bool PhotoStore::validRecord(const ii::json::Object &record) {
    if (record.field("schema") != 1 || !hex(record.field("id").text())
        || record.field("name").text().empty() || record.field("name").text().size() > 256
        || (record.field("media") != "photo" && record.field("media") != "video")
        || record.contains("identifier") || record.contains("path") || record.contains("token")
        || json(record).size() > 32 * 1024) return false;
    const auto resources = record.field("resources").array(); if (resources.empty() || resources.size() > 8) return false;
    for (const auto &value : resources) {
        const auto r=value.object();
        const auto size=ii::core::parse_integer(r.field("size").text()).value_or(-1);
        const bool ok=size>0;
        const auto role = r.field("role").text(), name = r.field("name").text();
        if (!ok || size <= 0 || size > (1LL << 40) || !hex(r.field("hash").text())
            || name.empty() || name.size() > 256 || name.contains('/') || name.contains('\\') || name.contains('\0')
            || (role != "photo" && role != "video" && role != "pairedVideo" && role != "alternatePhoto")) return false;
    }
    return true;
}
ii::json::Array PhotoStore::catalog() {
    ii::json::Array result; m_paths.clear();
    if (!intact()) return result;
    for(const auto& path:scanFiles(m_photos,true,".societyphoto")) {
        if (m_cancelled) { fail("The photo session ended."); return {}; }
        if (!confined(m_root, path)) { fail("A photo alias was redirected."); break; }
        const auto record = readJson(path); if (!validRecord(record)) continue;
        const auto id = record.field("id").text();
        if (m_paths.contains(id)) continue;
        m_paths[id]=path; result.push_back(record);
        if (result.size() >= 100000) { fail("The photo catalog limit was reached."); break; }
    }
    std::vector<ii::json::Object> sorted; for (const auto &value : result) sorted.push_back(value.object());
    std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) { return a.field("id").text() < b.field("id").text(); });
    result = {}; for (const auto &record : sorted) result.push_back(record);
    return result;
}
ii::json::Object PhotoStore::readRecord(const std::string &id) const {
    if (m_cancelled) return {};
    const auto path = lookup(m_paths,id, m_photos + '/' + id + ".societyphoto"); if (!hex(id) || !confined(m_root, path)) return {};
    const auto record = readJson(path); return validRecord(record) && record.field("id") == id ? record : ii::json::Object();
}
bool PhotoStore::writeRecord(const ii::json::Object &record, const std::string &location) {
    if (!intact() || !validRecord(record)) return fail("The photo object is invalid.");
    const auto id = record.field("id").text();
    const auto path = location.empty() ? lookup(m_paths,id, m_photos + '/' + id + ".societyphoto") : location;
    if (!confined(m_photos, path)) return fail("The photo object is outside Photos.");
    if (exists(path)) {
        const auto existing = readJson(path);
        if (!validRecord(existing) || existing.field("id") != id) return fail("A different file already occupies this photo alias name.");
    }
    if (readJson(path) != record && !writeJson(m_root, path, record)) return fail("Could not save the photo alias.");
    m_paths[id] = path; return true;
}
std::string PhotoStore::cachePath(const std::string &digest) const {
    if (!hex(digest)) return {};
    const auto path = m_private + "/originals/" + digest;
    return confined(m_root, path) ? path : std::string();
}
std::string PhotoStore::resourcePath(const std::string &id, int index) const {
    const auto resources = readRecord(id).field("resources").array();
    return index >= 0 && index < resources.size() ? cachePath(resources[index].object().field("hash").text()) : std::string();
}
std::string PhotoStore::previewPath(const std::string &id) const {
    const auto path = m_photos + "/.previews/" + id + ".jpg";
    return hex(id) && confined(m_root, path) ? path : std::string();
}
bool PhotoStore::cacheValid(const ii::json::Object &resource) const {
    const auto path = cachePath(resource.field("hash").text());
    return !path.empty() && ordinary(path) && fileSize(path) == ii::core::parse_integer(resource.field("size").text()).value_or(-1)
        && hashResource(path) == resource.field("hash").text();
}
bool PhotoStore::hasOriginal(const std::string &id) {
    if (!intact()) return false;
    const auto record = readRecord(id); if (record.empty() || record.field("deleted").flag()) return false;
    const auto local = lookup(m_references,id);
    const auto access = m_library->access();
    if ((access == Access::Full || access == Access::Limited) && !local.field("unavailable").flag()
        && !local.field("identifier").text().empty() && local.field("content") == contentId(record.field("resources").array())) return true;
    for (const auto &resource : record.field("resources").array()) if (!cacheValid(resource.object())) return false;
    return true;
}
bool PhotoStore::remember(const Asset &asset, const std::string &id, const ii::json::Object &record) {
    ii::json::Array tokens;
    for (const auto &resource : asset.resources) tokens.push_back(resource.token);
    const ii::json::Object reference{{"identifier", asset.identifier}, {"stamp", asset.stamp}, {"cloud", asset.cloudIdentifier},
        {"tokens", tokens}, {"content", contentId(record.field("resources").array())}, {"unavailable", false}};
    if (!saveReference(id, reference)) return false;
    m_galleryAliases[hash(asset.identifier)] = id;
    return true;
}
ii::json::Array PhotoStore::loadGalleryCatalog() {
    const auto path = m_private + "/gallery-catalog.json";
    if (!confined(m_root, path)) return {};
    const auto cached=readJson(path,128*1024*1024);
    if (cached.field("schema") != 1 || cached.field("container") != containerId()) return {};
    ii::json::Array rows;
    for (const auto &value : cached.field("rows").array()) {
        auto row = value.object();
        const auto id = row.field("id").text(), key = row.field("galleryKey").text();
        if (!hex(id) || !hex(key)) return {};
        const auto fileName=row.field("previewFile").text(); row.erase("previewFile");
        if (!fileName.empty() && fileName != id + ".jpg" && fileName != "gallery-" + key + ".jpg") return {};
        const auto preview = m_photos + "/.previews/" + fileName;
        row["preview"] = fileName.empty() || !confined(m_root, preview) ? std::string() : fileUrl(preview);
        rows.push_back(row);
        if (rows.size() > 100000) return {};
    }
    return rows;
}
bool PhotoStore::saveGalleryCatalog(const ii::json::Array &rows) {
    if (!intact()) return false;
    ii::json::Array compact;
    for (const auto &value : rows) {
        auto row = value.object();
        row["previewFile"]=leaf(row.field("preview").text()); row.erase("preview");
        compact.push_back(row);
    }
    return writeJson(m_root, m_private + "/gallery-catalog.json", {{"schema", 1}, {"container", containerId()}, {"rows", compact}})
        || fail("Could not save the gallery startup catalog.");
}
void PhotoStore::prioritize(const std::vector<std::string> &keys) {
    std::lock_guard lock(m_priorityMutex);
    m_visibleKeys = keys;
}
std::string PhotoStore::galleryPreview(const std::string &key) const {
    const auto path = m_photos + "/.previews/gallery-" + key + ".jpg";
    return hex(key) && confined(m_root, path) ? path : std::string();
}
bool PhotoStore::saveGallery(const std::string &key, const ii::json::Object &entry) {
    const auto path = m_private + "/gallery/" + key + ".json";
    if (!intact() || !hex(key) || !confined(m_root, path)) return fail("The gallery index was redirected.");
    if (lookup(m_gallery,key) != entry && !writeJson(m_root, path, entry)) return fail("Could not save the gallery index.");
    m_gallery[key] = entry;
    return true;
}
ii::json::Object PhotoStore::galleryRow(const std::string &key) {
    const auto entry = lookup(m_gallery,key);
    const auto alias = lookup(m_galleryAliases,key);
    const auto record = readRecord(alias);
    if (record.field("deleted").flag()) return {};
    auto row = record;
    if (row.empty()) row = {{"id", key}, {"name", entry.field("name")}, {"media", entry.field("media")},
        {"created", entry.field("created")}, {"resources", ii::json::Array{}}, {"indexing", true}};
    auto preview = galleryPreview(key);
    // Keep the previous preview visible during a native edit. Replace atomically.
    if (!ordinary(preview)) preview = previewPath(alias);
    row["galleryKey"] = key;
    row["preview"]=ordinary(preview)?fileUrl(preview):std::string{};
    row["previewStamp"]=ordinary(preview)?std::to_string(modified(preview))+":"+std::to_string(fileSize(preview)):std::string{};
    return row;
}
ii::json::Array PhotoStore::gallery() {
    ii::json::Array result;
    for (auto it = m_gallery.begin(); it != m_gallery.end(); ++it) {
        if (m_cancelled) return {};
        const auto row = galleryRow(it->first);
        if (!row.empty()) result.push_back(row);
    }
    return result;
}
bool PhotoStore::indexGallery(const Snapshot &snapshot, const GalleryProgress &progress) {
    // Persist lightweight discovery separately from portable objects, whose
    // resource hashes still require complete originals. Never send this local
    // index or native identifiers to peers.
    std::set<std::string> seen;
    for (const auto &asset : snapshot.assets) {
        if (!intact()) return false;
        const auto key = hash(asset.identifier); seen.insert(key);
        auto entry = lookup(m_gallery,key);
        entry["schema"] = 1; entry["container"] = containerId();
        entry["identifier"] = asset.identifier; entry["stamp"] = asset.stamp;
        entry["name"] = safeName(asset.name); entry["media"] = asset.media;
        entry["created"] = asset.created;
        if (!saveGallery(key, entry)) return false;
    }
    if (snapshot.complete) {
        for (const auto &key : keysOf(m_gallery)) if (!seen.contains(key)) {
            const auto path = m_private + "/gallery/" + key + ".json";
            if (!confined(m_root, path) || !removeFile(path)) return fail("Could not update the gallery index.");
            m_gallery.erase(key);
        }
    }
    auto rows = gallery();
    std::map<std::string, std::ptrdiff_t> rowPositions;
    for (std::ptrdiff_t i = 0; i < rows.size(); ++i) rowPositions[rows[i].object().field("galleryKey").text()] = i;
    if (!saveGalleryCatalog(rows)) return false;
    if (progress) progress(rows, true);
    auto checkpoint=std::chrono::steady_clock::now();
    int pendingCheckpoint = 0;
    std::vector<Asset> assets = snapshot.assets;
    std::sort(assets.begin(), assets.end(), [](const Asset &a, const Asset &b) {
        return a.created == b.created ? hash(a.identifier) < hash(b.identifier) : a.created < b.created;
    });
    std::map<std::string, int> positions;
    std::deque<int> pending;
    for (int i = 0; i < assets.size(); ++i) { positions[hash(assets[i].identifier)] = i; pending.push_back(i); }
    std::vector<std::string> appliedKeys; bool first = true;
    while (!pending.empty()) {
        if (!intact()) return false;
        std::vector<std::string> keys;
        { std::lock_guard lock(m_priorityMutex); keys = m_visibleKeys; }
        if (first || keys != appliedKeys) {
            first = false; appliedKeys = keys;
            int begin = assets.size(), end = -1;
            for (const auto &key : keys) if (positions.contains(key)) {
                begin = std::min(begin, positions[key]); end = std::max(end, positions[key]);
            }
            if (end < 0) { end = assets.size() - 1; begin = std::max(0, end - 23); }
            const auto distance = [begin, end](int index) { return index < begin ? begin - index : std::max(0, index - end); };
            std::sort(pending.begin(), pending.end(), [&](int a, int b) {
                return distance(a) == distance(b) ? a < b : distance(a) < distance(b);
            });
        }
        const auto asset=assets[pending.front()]; pending.pop_front();
        const auto key = hash(asset.identifier); auto entry = lookup(m_gallery,key);
        const auto path = galleryPreview(key);
        if (entry.field("previewStamp") == asset.stamp && ordinary(path) && previewReadable(path)) continue;
        const auto alias = lookup(m_galleryAliases,key); const auto local = lookup(m_references,alias);
        if (readRecord(alias).field("deleted").flag()) continue;
        const auto canonical = previewPath(alias);
        const auto temporary = m_private + "/incoming/gallery-" + key + ".jpg";
        if (path.empty() || !confined(m_root, temporary)) return fail("The gallery preview was redirected.");
        if (!prepareParent(m_root, temporary)) return fail("Could not prepare the gallery preview.");
        removeFile(temporary);
        std::string error;
        const bool reuse = local.field("stamp") == asset.stamp && ordinary(canonical) && previewReadable(canonical);
        const bool ready = reuse ? copy(canonical, temporary) : m_library->preview(asset.identifier, temporary, &error);
        if (!ready || !previewReadable(temporary)) { removeFile(temporary); continue; }
        const bool copied=prepareParent(m_root,path) && io::copyFile(io::path(temporary),io::path(path),true,16*1024*1024);
        removeFile(temporary);
        if(!copied) return fail("Could not commit the gallery preview.");
        entry["previewStamp"] = asset.stamp;
        if (!saveGallery(key, entry)) return false;
        const auto row = galleryRow(key);
        if (rowPositions.contains(key)) rows[rowPositions[key]] = row;
        if (progress) progress({row}, false);
        if (++pendingCheckpoint >= 32 || std::chrono::steady_clock::now()-checkpoint>=std::chrono::seconds(1)) {
            if (!saveGalleryCatalog(rows)) return false;
            pendingCheckpoint = 0; checkpoint=std::chrono::steady_clock::now();
        }
    }
    return saveGalleryCatalog(rows);
}

bool PhotoStore::refresh(const Progress &progress, const GalleryProgress &galleryProgress) {
    return refreshContents(false, progress, galleryProgress);
}
bool PhotoStore::importLibrary(const Progress &progress, const GalleryProgress &galleryProgress) {
    return refreshContents(true, progress, galleryProgress);
}
bool PhotoStore::refreshContents(bool includeLibrary, const Progress &progress, const GalleryProgress &galleryProgress) {
    m_error.clear(); if (!intact()) return false;
    std::optional<Snapshot> initialSnapshot;
    const auto initiallyEmpty = [this] {
        return hasNoFiles(m_root, m_private) && hasNoFiles(m_root, m_photos);
    };
    if (initiallyEmpty()) {
        const auto access = m_library->access();
        if (includeLibrary && (access == Access::Full || access == Access::Limited)) {
            initialSnapshot = m_library->scan(&m_error);
            if (!m_error.empty() || !intact()) return false;
        }
        // An empty first connection has no deletion history or payload to
        // persist. Recheck after scanning before skipping the process lock.
        if ((!initialSnapshot || initialSnapshot->assets.empty()) && initiallyEmpty()) {
            if (galleryProgress) galleryProgress({}, true);
            return true;
        }
    }
    if (!prepareParent(m_root, m_private + "/operation.lock")) return fail("Could not prepare the photo operation.");
    auto lock=acquire(m_private+"/operation.lock");
    if (!bool(lock)) return fail("Another Society photo operation is in progress.");
    if (!load()) return false;
    // A different process may have committed photo history after preflight.
    // Its persisted state must be compared with a scan taken under our lock.
    if (initialSnapshot && (!m_references.empty() || !m_gallery.empty() || !m_paths.empty()
        || exists(m_private + "/index.json"))) initialSnapshot.reset();
    pruneExports();
    if (includeLibrary) return refreshImpl(progress, galleryProgress, std::move(initialSnapshot));
    if (!importLooseFiles()) return false;
    for (auto entry = m_gallery.begin(); entry != m_gallery.end(); ++entry) {
        const auto preview = galleryPreview(entry->first);
        const auto canonical = previewPath(lookup(m_galleryAliases,entry->first));
        if (ordinary(preview) && previewReadable(preview)) continue;
        if (!ordinary(canonical) || !previewReadable(canonical)) continue;
        if(!prepareParent(m_root,preview) || !io::copyFile(io::path(canonical),io::path(preview),true,16*1024*1024))
            return fail("Could not repair the stored gallery preview.");
    }
    if (!saveGalleryCatalog(gallery())) return false;
    if (galleryProgress) galleryProgress(gallery(), true);
    return true;
}
bool PhotoStore::refreshImpl(const Progress &progress, const GalleryProgress &galleryProgress, std::optional<Snapshot> initialSnapshot) {
    const auto access = m_library->access();
    if (access != Access::Full && access != Access::Limited) { m_local["complete"] = false; return save() && importLooseFiles(); }
    auto snapshot = initialSnapshot ? std::move(*initialSnapshot) : m_library->scan(&m_error);
    if (!m_error.empty()) { m_local["complete"] = false; save(); return false; }
    if (!intact()) return false;
    if (!snapshot.revision.empty() && m_local.field("libraryRevision").text() != snapshot.revision)
        m_local["complete"] = false;
    if (!indexGallery(snapshot, galleryProgress)) return false;
    if (!m_library->resolveIdentifiers(snapshot, &m_error)) return false;
    std::set<std::string> seen; std::map<std::string, std::string> nativeIds, cloudIds;
    for (auto i = m_references.begin(); i != m_references.end(); ++i) {
        nativeIds[i->second.field("identifier").text()] = i->first;
        const auto cloud = i->second.field("cloud").text(); if (!cloud.empty()) cloudIds[cloud] = i->first;
    }
    for (auto i = m_paths.begin(); i != m_paths.end(); ++i) {
        const auto cloud = readRecord(i->first).field("cloud").text(); if (!cloud.empty()) cloudIds[cloud] = i->first;
    }
    std::string firstError;
    for (const auto &asset : snapshot.assets) {
        const auto update = [&]() -> bool {
        if (!intact()) return false;
        seen.insert(asset.identifier); std::string id = lookup(nativeIds,asset.identifier);
        if (id.empty() && !asset.cloudIdentifier.empty()) id = lookup(cloudIds,asset.cloudIdentifier);
        if (id.empty()) for (const auto &resource : asset.resources) {
            const auto imported = importedPhotoId(resource.name);
            if (!readRecord(imported).empty()) { id = imported; break; }
        }
        auto record = readRecord(id);
        if (record.field("deleted").flag()) {
            // Society deletion affects the container alias only. The native
            // library remains a read source, including during explicit import.
            return true;
        }
        const auto local = lookup(m_references,id);
        if (!record.empty() && asset.resources.size() != record.field("resources").array().size()) {
            // A partially published multi-resource native import must not
            // shrink the portable object or advertise missing originals.
            bool imported = false;
            for (const auto &resource : asset.resources) imported |= importedPhotoId(resource.name) == id;
            if (imported) {
                if (!local.field("identifier").text().empty()) {
                    auto unavailable = local; unavailable["unavailable"] = true;
                    if (!saveReference(id, unavailable)) return false;
                }
                return fail("Waiting for all resources of this photo to finish importing.");
            }
        }
        // A remote resource revision must not be replaced by an unchanged
        // local copy while that revision is waiting to arrive.
        if (!record.empty() && local.field("stamp") == asset.stamp
            && local.field("content") != contentId(record.field("resources").array())) return true;
        if (!record.empty() && local.field("stamp") == asset.stamp && !local.field("unavailable").flag()
            && local.field("content") == contentId(record.field("resources").array()) && exists(previewPath(id))) return true;
        // Imports discovered after a crash retain the originating Society ID.
        ii::json::Array resources;
        for (const auto &resource : asset.resources) {
            const auto temporary = m_private + "/incoming/export-" + uniqueId();
            if (!prepareParent(m_root, temporary)) return fail("Could not prepare the photo original.");
            if (!m_library->exportResource(asset.identifier, resource.token, temporary, &m_error)) { removeFile(temporary); return false; }
            const auto digest = hashResource(temporary, &m_error); const auto size = fileSize(temporary);
            if (digest.empty() || size <= 0) { removeFile(temporary); return fail("The photo original is unavailable."); }
            // Discovery hashes a transient native export. Retain only the
            // reference and preview; a transfer stages an original on demand.
            removeFile(temporary);
            std::string name = resource.name;
            const int resourceIndex = resources.size();
            if (!record.empty() && resourceIndex < record.field("resources").array().size()) name = record.field("resources").array()[resourceIndex].object().field("name").text();
            resources.push_back(ii::json::Object{{"name", safeName(name)}, {"role", resource.role}, {"hash", digest}, {"size", std::to_string(size)}});
        }
        if (resources.empty()) return true;
        if (id.empty()) id = contentId(resources);
        if (record.empty()) record = readRecord(id); // Identical bytes from another library.
        if (record.empty()) record = {{"schema", 1}, {"id", id}, {"name", safeName(asset.name)}, {"media", asset.media},
            {"created", asset.created}, {"deleted", false}};
        record["resources"] = resources;
        if (!asset.cloudIdentifier.empty() && record.field("cloud").text().empty()) record["cloud"] = asset.cloudIdentifier;
        const auto preview = previewPath(id), temporary = m_private + "/incoming/preview-" + id + ".jpg";
        if (preview.empty() || !confined(m_root, temporary)) return fail("The photo preview location was redirected.");
        if (!prepareParent(m_root, temporary)) return fail("Could not prepare the photo preview.");
        removeFile(temporary);
        const auto galleryKey = hash(asset.identifier);
        const auto cached = lookup(m_gallery,galleryKey);
        const auto cachedPreview = galleryPreview(galleryKey);
        const bool ready = cached.field("previewStamp") == asset.stamp && ordinary(cachedPreview);
        if (!(ready ? copy(cachedPreview, temporary) : m_library->preview(asset.identifier, temporary, &m_error))) {
            removeFile(temporary); return false;
        }
        const auto previewHash = hashResource(temporary, &m_error);
        if (previewHash.empty()) { removeFile(temporary); return false; }
        record["previewHash"] = previewHash;
        if (hashResource(preview) != previewHash) {
            if(!prepareParent(m_root,preview) || !io::copyFile(io::path(temporary),io::path(preview),true,16*1024*1024)) {
                removeFile(temporary);
                return fail("Could not save the photo preview.");
            }
        }
        removeFile(temporary);
        if (!remember(asset, id, record) || !writeRecord(record)) return false;
        if (galleryProgress) galleryProgress({galleryRow(galleryKey)}, false);
        if (progress) progress(record);
        nativeIds[asset.identifier] = id; if (!asset.cloudIdentifier.empty()) cloudIds[asset.cloudIdentifier] = id;
        return true;
        };
        if (!update()) {
            if (firstError.empty()) firstError = m_error.empty() ? std::string("A photo original is not available yet.") : m_error;
            m_error.clear(); if (!intact()) return false;
        }
    }
    // Only two consecutive complete snapshots can establish a native deletion.
    // Losing permission, limited selection and failed scans break that chain.
    if (snapshot.complete) {
        const auto identifiers = keysOf(m_references);
        for (const auto &id : identifiers) {
            if (m_cancelled) return false;
            auto local = lookup(m_references,id);
            if (seen.contains(local.field("identifier").text()) || local.field("unavailable").flag()) continue;
            auto record = readRecord(id);
            if (m_local.field("complete").flag() && !record.empty() && !record.field("deleted").flag()) { record["deleted"] = true; if (!writeRecord(record)) return false; }
            local["unavailable"] = true; if (!saveReference(id, local)) return false;
        }
    }
    m_local["complete"] = snapshot.complete;
    m_local["libraryRevision"] = snapshot.revision;
    if (!save() || !importLooseFiles() || !saveGalleryCatalog(gallery())) return false;
    // A verified original can be a viewing cache downloaded from the host.
    // Native originals are read sources. Container refresh, explicit library
    // import and transfer completion never register them in the OS library.
    return firstError.empty() || fail(firstError);
}
bool PhotoStore::prepare(const std::string &id) {
    m_error.clear(); if (!intact()) return false;
    const auto record = readRecord(id); if (record.empty() || record.field("deleted").flag()) return fail("The photo is unavailable.");
    const auto resources = record.field("resources").array(); const auto local = lookup(m_references,id);
    const auto tokens = local.field("tokens").array();
    for (int i = 0; i < resources.size(); ++i) {
        const auto resource = resources[i].object(); if (cacheValid(resource)) continue;
        if (local.field("identifier").text().empty() || i >= tokens.size() || local.field("unavailable").flag()) return fail("Waiting for a device with this photo original.");
        const auto path = cachePath(resource.field("hash").text()), temporary = m_private + "/incoming/read-" + uniqueId();
        if (path.empty() || !prepareParent(m_root, temporary)) return fail("Could not prepare the photo original.");
        if (!m_library->exportResource(local.field("identifier").text(), tokens[i].text(), temporary, &m_error)) { removeFile(temporary); return false; }
        if (hashResource(temporary) != resource.field("hash").text()) { removeFile(temporary); return fail("The original changed. Refresh Photos before transferring it."); }
        if (!intact() || !prepareParent(m_root, path) || !publish(temporary, path)) { removeFile(temporary); return fail("Could not stage the photo original."); }
    }
    return true;
}
bool PhotoStore::consumeImpl(const std::string &id) {
    const auto record = readRecord(id); if (record.empty() || record.field("deleted").flag()) return fail("The photo is unavailable.");
    for (const auto &resource : record.field("resources").array()) {
        if (!cacheValid(resource.object())) return fail("Waiting for the complete photo original.");
    }
    return intact();
}
bool PhotoStore::consume(const std::string &id) {
    m_error.clear(); if (!intact()) return false;
    if (!prepareParent(m_root, m_private + "/operation.lock")) return fail("Could not prepare the photo operation.");
    auto lock=acquire(m_private+"/operation.lock");
    return (bool(lock) || fail("Another Society photo operation is in progress.")) && consumeImpl(id);
}
bool PhotoStore::importLooseFiles() {
    for(const auto& path:scanFiles(m_photos,true)) {
        if(path.ends_with(".societyphoto") || io::text(io::path(path).lexically_relative(io::path(m_photos))).starts_with('.')) continue;
        if (m_cancelled) return false;
        if (!intact() || !confined(m_photos, path) || !ordinary(path)) continue;
        const auto mime = mediaType(path);
        const auto media = mime.starts_with("image/") ? std::string("photo") : mime.starts_with("video/") ? std::string("video") : std::string();
        if (media.empty()) continue;
        const auto digest = hashResource(path, &m_error); if (digest.empty()) return false;
        const ii::json::Array resources{ii::json::Object{{"name", safeName(leaf(path))}, {"role", media}, {"hash", digest}, {"size", std::to_string(fileSize(path))}}};
        const auto id = contentId(resources), cache = cachePath(digest);
        if (cache.empty() || (!exists(cache) && (!prepareParent(m_root, cache) || !copy(path, cache)))) return fail("Could not prepare the photo import.");
        auto record = readRecord(id);
        if (record.field("deleted").flag()) continue;
        if (record.empty()) record = {{"schema", 1}, {"id", id}, {"name", safeName(leaf(path))}, {"media", media},
            {"resources", resources}, {"created", ii::core::iso_utc(modified(path))}, {"deleted", false}};
        if (media == "photo" && !exists(previewPath(id))) {
            const auto preview=previewPath(id);
            if (!preview.empty() && prepareParent(m_root,preview) && writePreview(path,preview))
                record["previewHash"]=hashResource(preview);
        }
        auto location=lookup(m_paths,id,io::text(io::path(path).parent_path()/(id+".societyphoto")));
        if(!writeRecord(record,location) || !consumeImpl(id)) return false;
        // A user's Photos file remains in place. The portable alias and verified
        // cache are container data; neither is an OS photo-library registration.
    }
    return true;
}
bool PhotoStore::trash(const std::string &id) {
    m_error.clear(); if (!intact()) return false;
    if (!prepareParent(m_root, m_private + "/operation.lock")) return fail("Could not prepare the photo operation.");
    auto lock=acquire(m_private+"/operation.lock");
    if (!bool(lock)) return fail("Another Society photo operation is in progress.");
    auto record = readRecord(id); if (record.empty()) return fail("The photo is unavailable.");
    record["deleted"] = true; return writeRecord(record);
}
bool PhotoStore::addFiles(const std::vector<std::string> &paths) {
    m_error.clear(); if (!intact()) return false;
    for (const auto &path : paths) {
        if (!ordinary(path)) return fail("Choose an ordinary photo or video file.");
        const auto mime = mediaType(path);
        if (!mime.starts_with("image/") && !mime.starts_with("video/")) return fail("Choose a photo or video file.");
        auto destination = m_photos + '/' + safeName(leaf(path));
        if (exists(destination)) destination = m_photos + '/' + uniqueId() + '-' + safeName(leaf(path));
        if (!prepareParent(m_root, destination) || !copy(path, destination)) return fail("Could not add the photo to Society.");
    }
    return refresh();
}
std::string PhotoStore::originalForViewing(const std::string &id) {
    if (!prepare(id)) return {};
    const auto resources=readRecord(id).field("resources").array();
    if(resources.empty()) return {};
    const auto resource=resources.front().object();
    const auto directory = m_private + "/viewing";
    if (!confined(m_root, directory) || !mkdirs(directory)) return {};
    const auto path = directory + '/' + id + '-' + safeName(resource.field("name").text());
    if (!confined(m_root, path)) return {};
    if (exists(path)) removeFile(path);
    return copy(resourcePath(id, 0), path) ? path : std::string();
}
std::vector<std::string> PhotoStore::originalsForSharing(const std::string &id) {
    if (!prepare(id)) return {};
    const auto resources = readRecord(id).field("resources").array();
    const auto directory = m_private + "/viewing/" + id;
    if (!confined(m_root, directory) || !mkdirs(directory)) { fail("Could not prepare the original for sharing."); return {}; }
    std::vector<std::string> paths;
    for (int i = 0; i < resources.size(); ++i) {
        const auto path = directory + '/' + std::to_string(i) + '-' + safeName(resources[i].object().field("name").text());
        if (!confined(m_root, path)) { fail("The original export path is unavailable."); return {}; }
        if (exists(path)) removeFile(path);
        if (!copy(resourcePath(id, i), path)) { fail("Could not export the photo original."); return {}; }
        paths.push_back(path);
    }
    return paths;
}
bool PhotoStore::duplicate(const std::string &id) {
    if (!prepare(id)) return false;
    if (!prepareParent(m_root, m_private + "/operation.lock")) return fail("Could not prepare the photo operation.");
    auto lock=acquire(m_private+"/operation.lock");
    if (!bool(lock)) return fail("Another Society photo operation is in progress.");
    auto record = readRecord(id); if (record.empty() || record.field("deleted").flag()) return fail("The photo is unavailable.");
    const auto newId=hash(uniqueId());
    record["id"] = newId;
    // A separate alias identity represents the user's copy while both aliases
    // can share the same verified container resources.
    return writeRecord(record) && consumeImpl(newId);
}
std::set<std::string> PhotoStore::containerOwnedOriginals() const {
    const auto access = m_library->access();
    std::set<std::string> result;
    for (auto item = m_paths.begin(); item != m_paths.end(); ++item) {
        const auto record = readRecord(item->first);
        if (record.field("deleted").flag()) continue;
        const auto resources = record.field("resources").array();
        const auto local = lookup(m_references,item->first);
        if ((access != Access::Full && access != Access::Limited)
            || local.field("identifier").text().empty() || local.field("unavailable").flag()
            || local.field("tokens").array().size() != resources.size()
            || local.field("content") != contentId(resources))
            for (const auto &resource : resources) result.insert(resource.object().field("hash").text());
    }
    return result;
}
void PhotoStore::releaseExports() {
    if (!intact()) return;
    const auto owned = containerOwnedOriginals();
    for (auto i = m_references.begin(); i != m_references.end(); ++i) {
        if (m_cancelled) return;
        const auto local = i->second;
        if (local.field("identifier").text().empty() || local.field("unavailable").flag() || local.field("tokens").array().empty()) continue;
        for (const auto &resource : readRecord(i->first).field("resources").array()) {
            const auto digest = resource.object().field("hash").text(), path = cachePath(digest);
            if (!path.empty() && !owned.contains(digest)) removeFile(path);
        }
    }
}
void PhotoStore::releasePhoto(const std::string &id) {
    const auto local = lookup(m_references,id);
    if (local.field("identifier").text().empty() || local.field("unavailable").flag()
        || local.field("tokens").array().empty()) return;
    const auto owned = containerOwnedOriginals();
    for (const auto &value : readRecord(id).field("resources").array()) {
        const auto digest = value.object().field("hash").text();
        if (lookup(m_leases,digest).empty() && !owned.contains(digest)) { const auto path = cachePath(digest); if (!path.empty()) removeFile(path); }
    }
}
void PhotoStore::pruneExports() {
    const auto now = nowMillis();
    const auto owned = containerOwnedOriginals();
    // Viewing copies and abandoned transfers are temporary too. Never follow
    // redirected files or purge the NAS's committed originals here.
    for (const auto &directory : {m_private + "/viewing", m_private + "/incoming"}) {
        if (!confined(m_root, directory)) continue;
        for(const auto& path:scanFiles(directory)) {
            if (m_cancelled) return;
            const std::int64_t age = hex(leaf(path)) ? 7LL * 24 * 60 * 60 * 1000 : 24LL * 60 * 60 * 1000;
            if (confined(m_root, path) && ordinary(path) && now - modified(path) > age) removeFile(path);
        }
    }
    for(auto &[digest,leases]:m_leases) for(auto i=leases.begin();i!=leases.end();)
        if (now - i->second > 60 * 60 * 1000) i = leases.erase(i); else ++i;
    for (auto i = m_references.begin(); i != m_references.end(); ++i) {
        if (m_cancelled) return;
        const auto local = i->second;
        if (local.field("identifier").text().empty() || local.field("unavailable").flag() || local.field("tokens").array().empty()) continue;
        for (const auto &value : readRecord(i->first).field("resources").array()) {
            const auto digest = value.object().field("hash").text(), path = cachePath(digest);
            if (!path.empty() && !owned.contains(digest) && lookup(m_leases,digest).empty() && exists(path)
                && now - modified(path) > 10 * 60 * 1000) removeFile(path);
        }
    }
}
ii::json::Object PhotoStore::command(const ii::json::Object &request) {
    m_error.clear(); const auto failed = [this](const std::string &message) { fail(message); return ii::json::Object{{"ok", false}, {"error", message}}; };
    try {
    if (!intact()) return failed(m_error);
    const auto id = request.field("id").text(), action = request.field("action").text();
    if (readRecord(id).empty() && !m_paths.contains(id)) catalog();
    const auto record = readRecord(id); if (record.empty() || record.field("deleted").flag()) return failed("photo_unavailable");
    if (action == "available") return {{"ok", true}, {"available", hasOriginal(id)}};
    const auto lease = request.field("lease").text();
    if(!lease.empty() && !ii::core::is_uuid(lease)) return failed("invalid_photo_lease");
    if (action == "prepare") {
        if (!prepare(id)) return failed(m_error);
        if (!lease.empty()) for (const auto &value : record.field("resources").array())
            m_leases[value.object().field("hash").text()][lease] = nowMillis();
        return {{"ok", true}};
    }
    if (action == "release") {
        for (const auto &value : record.field("resources").array()) m_leases[value.object().field("hash").text()].erase(lease);
        releasePhoto(id); return {{"ok", true}};
    }
    if (action == "consume") return consume(id) ? ii::json::Object{{"ok", true}} : failed(m_error);
    const auto resources = record.field("resources").array();
    if (!request.field("resource").is_number()) return failed("invalid_resource");
    const auto index = request.field("resource").int32(-1);
    if (index < 0 || index >= resources.size()) return failed("invalid_resource");
    const auto resource = resources[index].object(); const auto path = resourcePath(id, index);
    if (path.empty()) return failed("resource_redirected");
    const auto incoming = m_private + "/incoming/" + resource.field("hash").text();
    if (!confined(m_root, incoming)) return failed("resource_redirected");
    const std::int64_t size = ii::core::parse_integer(resource.field("size").text()).value_or(-1);
    if (action == "begin") {
        if (cacheValid(resource)) return {{"ok", true}, {"offset", std::to_string(size)}};
        if (freeBytes(m_root) < size + 16 * 1024 * 1024) return failed("insufficient_storage");
        if (!prepareParent(m_root, incoming)) return failed("could_not_create_transfer");
        provider::Device file(false);
        file.open(io::path(incoming),{.read=true,.write=true,.noFollow=true});
        if (file.size() > size && !file.resize(0)) return failed("invalid_partial_transfer");
        return {{"ok", true}, {"offset", std::to_string(file.size())}};
    }
    if (action == "commit") {
        if (cacheValid(resource)) return {{"ok", true}};
        if (fileSize(incoming) != size || hashResource(incoming) != resource.field("hash").text()) { removeFile(incoming); return failed("resource_hash_mismatch"); }
        if (!prepareParent(m_root, path) || !publish(incoming, path)) return failed("resource_commit_failed");
        return {{"ok", true}};
    }
    const auto parsedOffset=ii::core::parse_integer(request.field("offset").text());
    if(!parsedOffset || *parsedOffset<0 || *parsedOffset>size) return failed("invalid_offset");
    const auto offset=*parsedOffset;
    if (action == "read") {
        if (!lease.empty()) {
            auto &leases = m_leases[resource.field("hash").text()];
            if (!leases.contains(lease)) return failed("photo_transfer_expired");
            leases[lease] = nowMillis();
        }
        if(!ordinary(path) || fileSize(path)!=size) return failed("original_unavailable");
        auto file=provider::File::openRead(io::path(path));
        if(!file->seek(offset)) return failed("original_unavailable");
        const auto data=file->read(std::min(ChunkBytes,size-offset));
        if(data.empty() && offset!=size) return failed("original_read_failed");
        return {{"ok",true},{"offset",std::to_string(offset)},{"data",ii::core::encode_base64(data)}};
    }
    if (action == "chunk") {
        const auto encoded=request.field("data").text();
        if(encoded.size()>std::size_t((ChunkBytes+2)/3*4)) return failed("invalid_chunk");
        const auto data=ii::core::decode_base64(encoded);
        if(!data || data->empty() || data->size()>ChunkBytes || data->size()>std::size_t(size-offset)) return failed("invalid_chunk");
        if(!prepareParent(m_root,incoming)) return failed("chunk_out_of_order");
        provider::Device file(false);
        file.open(io::path(incoming),{.read=true,.write=true,.noFollow=true});
        if(offset>file.size() || !file.seek(offset)) return failed("chunk_out_of_order");
        const auto length=std::int64_t(data->size());
        if(offset<file.size()) {
            string previous(data->size(),'\0');
            if(offset+length>file.size() || file.read(previous.data(),length)!=length || previous!=*data)
                return failed("chunk_replay_mismatch");
        } else {
            if(file.write(data->data(),length)!=length) return failed("chunk_write_failed");
            file.flush();
        }
        return {{"ok",true},{"offset",std::to_string(offset+length)}};
    }
    return failed("unsupported_photo_action");
    } catch(const std::exception&) { return failed("photo_operation_failed"); }
}
}
