#include <iiPhotoLibrary/PhotoLibrary.h>
#include <FileOperations.h>
#include <FileDigest.h>
#include <RecycleWindows.h>
#include <iiFileProviderNativeDevice.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiSDKCore/Core/Time/Utc.h>
#include <iiVisualCodec/ImageCodec.h>
#include <set>
#include <array>
#include <map>
#include <atomic>
#include <algorithm>
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>

namespace iiPhotoLibrary {
namespace {
using Microsoft::WRL::ComPtr;
namespace io=iiFileProvider::fsio;
namespace provider=iiFileProvider::native;
namespace fs=std::filesystem;
using std::string;
struct ComScope {
    HRESULT status = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~ComScope() { if (SUCCEEDED(status)) CoUninitialize(); }
};
std::string pathOf(IShellItem *item) {
    PWSTR value = nullptr;
    if (!item || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &value))) return {};
    const auto path=io::text(value); CoTaskMemFree(value); return path;
}
std::vector<std::string> libraryFolders(REFKNOWNFOLDERID identifier) {
    std::vector<std::string> result; ComPtr<IShellLibrary> library;
    if (FAILED(SHLoadLibraryFromKnownFolder(identifier, STGM_READ, IID_PPV_ARGS(&library)))) return result;
    ComPtr<IShellItemArray> folders;
    if (FAILED(library->GetFolders(LFF_FORCEFILESYSTEM, IID_PPV_ARGS(&folders)))) return result;
    DWORD count = 0; folders->GetCount(&count);
    for (DWORD i = 0; i < count; ++i) {
        ComPtr<IShellItem> folder;
        if (SUCCEEDED(folders->GetItemAt(i, &folder))) { const auto path = pathOf(folder.Get()); if (!path.empty()) result.push_back(path); }
    }
    return result;
}
/// Known folders and Windows libraries can be relocated. Never infer
/// access to a volume from its drive letter or from a filename extension.
string knownFolder(REFKNOWNFOLDERID id) {
    PWSTR buffer=nullptr;
    if(FAILED(SHGetKnownFolderPath(id,KF_FLAG_DEFAULT,nullptr,&buffer))) return {};
    auto result=io::text(buffer);
    CoTaskMemFree(buffer);
    return result;
}
std::vector<string> roots() {
    auto result=libraryFolders(FOLDERID_PicturesLibrary);
    auto videos=libraryFolders(FOLDERID_VideosLibrary);
    result.insert(result.end(),videos.begin(),videos.end());
    for(const auto& path:{knownFolder(FOLDERID_Pictures),knownFolder(FOLDERID_Videos)})
        if(!path.empty()) result.push_back(path);
    std::ranges::sort(result);
    result.erase(std::unique(result.begin(),result.end()),result.end());
    return result;
}
bool sourceAllowed(const string& path) {
    const auto file=io::path(path);
    if(!io::ordinary(file)) return false;
    for(const auto& root:roots()) if(io::confined(io::path(root),file)) return true;
    return false;
}
/// FILETIME counts 100 ns intervals since 1601. Native metadata supplies
/// stable UTC stamps without reading a cloud file's contents.
std::int64_t millis(FILETIME stamp) {
    ULARGE_INTEGER raw{};
    raw.LowPart=stamp.dwLowDateTime;
    raw.HighPart=stamp.dwHighDateTime;
    return std::int64_t(raw.QuadPart/10000)-11644473600000LL;
}
bool fail(std::string *error, const std::string &message) { if (error) *error = message; return false; }
class WindowsLibrary final : public PhotoLibrary {
    std::atomic_bool cancelled_{false};
public:
    void cancel() override { cancelled_=true; }
    std::string name() const override { return "Windows photo libraries"; }
    Access access() const override { return Access::Full; }
    void authorize(std::function<void()> finished) override { finished(); }
    Snapshot scan(std::string *error) override {
        ComScope com; Snapshot snapshot; snapshot.complete = true; std::set<std::string> seen; std::map<std::string, Asset> grouped;
        const auto folders = roots();
        for (const auto &root : folders) {
            WCHAR volume[MAX_PATH]{}; DWORD serial = 0;
            if(GetVolumePathNameW(io::path(root).c_str(),volume,MAX_PATH))
                GetVolumeInformationW(volume, nullptr, 0, &serial, nullptr, nullptr, nullptr, 0);
            snapshot.revision += root + ':' + std::to_string(serial) + ';';
            const auto directory=io::path(root);
            if(!io::ordinary(directory,true)) {snapshot.complete=false;continue;}
            std::error_code ec;
            for(fs::recursive_directory_iterator it(directory,ec),end;!ec && it!=end;it.increment(ec)) {
                if(cancelled_.load()) { fail(error,"Photo session ended."); return {}; }
                const auto& file=it->path();
                if(io::ordinary(file,true)) continue;
                it.disable_recursion_pending();
                if(!io::ordinary(file) || !io::confined(directory,file)) continue;
                const auto path=io::text(file);
                if(!seen.insert(path).second) continue;
                const auto extension=ii::core::ascii_lower(io::text(file.extension()));
                constexpr std::string_view images=".jpg.jpeg.png.heic.heif.avif.webp.bmp.tif.tiff.gif.dng.cr2.cr3.nef.arw.";
                constexpr std::string_view videos=".mp4.mov.avi.m4v.mkv.webm.wmv.mpeg.mpg.";
                if(extension.size()<2) continue;
                const string media=images.contains(extension+".")?"photo":videos.contains(extension+".")?"video":"";
                if(media.empty()) continue;
                WIN32_FILE_ATTRIBUTE_DATA attributes{};
                if(!GetFileAttributesExW(file.c_str(),GetFileExInfoStandard,&attributes)) { snapshot.complete=false;continue; }
                const auto name=io::text(file.filename()),imported=importedPhotoId(name);
                const auto index=imported.empty()?0:name[73]-'0';
                auto& asset=grouped[imported.empty()?path:imported];
                if(asset.identifier.empty() || index==0) {
                    asset.identifier=path;asset.name=name;asset.media=media;
                    asset.created=ii::core::iso_utc(millis(attributes.ftCreationTime));
                }
                auto length=(std::uint64_t(attributes.nFileSizeHigh)<<32)|attributes.nFileSizeLow;
                asset.stamp+=std::to_string(millis(attributes.ftLastWriteTime))+":"+std::to_string(length)+";";
                asset.resources.push_back({path,name,index==0?media:media=="video"?"pairedVideo":"alternatePhoto"});
            }
            if(ec) snapshot.complete=false;
        }
        for(auto& [key,asset]:grouped) {
            std::sort(asset.resources.begin(), asset.resources.end(), [](const Resource &a, const Resource &b) { return a.name < b.name; });
            snapshot.assets.push_back(asset);
        }
        if (folders.empty()) { snapshot.complete = false; fail(error, "The Windows Pictures library is unavailable."); }
        return snapshot;
    }
    bool preview(const std::string &id, const std::string &path, std::string *error) override {
        ComScope com; if (!sourceAllowed(id)) return fail(error, "The library photo is unavailable.");
        ComPtr<IShellItemImageFactory> factory;
        if(FAILED(SHCreateItemFromParsingName(io::path(id).c_str(),nullptr,IID_PPV_ARGS(&factory)))) return fail(error,"The photo thumbnail is unavailable.");
        HBITMAP bitmap = nullptr;
        if (FAILED(factory->GetImage({1024, 1024}, SIIGBF_THUMBNAILONLY, &bitmap))) return fail(error, "Windows is preparing this photo or video preview.");
        BITMAP shape{}; GetObject(bitmap, sizeof(shape), &shape);
        BITMAPINFO info{}; info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); info.bmiHeader.biWidth = shape.bmWidth;
        info.bmiHeader.biHeight = -shape.bmHeight; info.bmiHeader.biPlanes = 1; info.bmiHeader.biBitCount = 32; info.bmiHeader.biCompression = BI_RGB;
        if(shape.bmWidth<=0 || shape.bmWidth>4096 || shape.bmHeight<=0 || shape.bmHeight>4096) {
            DeleteObject(bitmap); return fail(error,"Invalid Windows thumbnail size.");
        }
        const auto w=unsigned(shape.bmWidth),h=unsigned(shape.bmHeight);
        std::vector<std::uint8_t> bgra(w*h*4);
        HDC dc=GetDC(nullptr);
        const bool ok=dc && GetDIBits(dc,bitmap,0,h,bgra.data(),&info,DIB_RGB_COLORS)==int(h);
        if(dc) ReleaseDC(nullptr,dc);
        DeleteObject(bitmap);
        if(!ok) return fail(error,"Could not read the photo thumbnail.");
        std::vector<std::uint8_t> rgb(w*h*3);
        for(std::size_t i=0;i<w*h;++i)
            for(unsigned j=0;j<3;++j) rgb[i*3+j]=bgra[i*4+2-j];
        auto jpeg=ii::image::encode_jpeg({w,h,ii::image::PixelFormat::rgb8,w*3,rgb},85);
        if(jpeg) try {
            provider::File::write(io::path(path),std::as_bytes(std::span(*jpeg))); return true;
        } catch(const std::exception&) {}
        return fail(error,"Could not save the photo preview.");
    }
    bool exportResource(const std::string &, const std::string &token, const std::string &path, std::string *error) override {
        ComScope com;
        return (sourceAllowed(token) && io::copyFile(io::path(token),io::path(path))) || fail(error,"The photo original is unavailable.");
    }
    std::string import(const ii::json::Object &record, const std::vector<std::string> &paths, std::string *error) override {
        ComScope com;
        try {
        const auto photos=knownFolder(FOLDERID_Pictures);
        if(photos.empty()) { fail(error,"Windows Pictures is unavailable."); return {}; }
        const auto directory=io::path(photos)/"Society";
        if(!io::confined(io::path(photos),directory)) { fail(error,"The Pictures directory was redirected."); return {}; }
        provider::File::createDirectories(directory);
        if(!io::ordinary(directory,true)) { fail(error,"Could not open the Society Pictures folder."); return {}; }
        const auto resources = record.field("resources").array(); if (resources.size() != paths.size()) return {};
        std::string first;
        for (int i = 0; i < resources.size(); ++i) {
            const auto path=directory/io::path(importedResourceName(record.field("id").text(),i,resources[i].field("name").text()));
            if(!io::confined(directory,path)) { fail(error,"The photo destination was redirected."); return {}; }
            const auto expected=resources[i].field("hash").text();
            if(fs::exists(path)) {
                if(provider::sha256File(path)!=expected) { fail(error,"A different original was preserved."); return {}; }
            } else {
                provider::AtomicSave output;
                output.open(path);
                provider::Device input(false);
                input.open(io::path(paths[i]),{.read=true,.existing=true,.noFollow=true});
                std::array<char,65536> buffer{};
                for(;;) {
                    auto count=input.read(buffer.data(),buffer.size());
                    if(!count) break;
                    if(count<0 || cancelled_.load() || output.device().write(buffer.data(),count)!=count) {
                        fail(error,"The photo import was interrupted."); return {};
                    }
                }
                output.device().flush(true);
                if(provider::sha256File(output.stagedPath())!=expected || !output.commit(false).succeeded) {
                    fail(error,"Could not verify the complete photo original."); return {};
                }
            }
            if(first.empty()) first=io::text(path);
        }
        return first;
        } catch(const std::exception& exception) { fail(error,exception.what()); return {}; }
    }
    bool trash(const std::string &id, std::string *error) override {
        ComScope com; const auto snapshot = scan(error);
        if(error && !error->empty()) return false;
        const auto imported=importedPhotoId(io::text(io::path(id).filename()));
        for (const auto &asset : snapshot.assets) {
            if (asset.identifier != id && (imported.empty() || importedPhotoId(asset.name) != imported)) continue;
            for (const auto &resource : asset.resources) {
                if (!sourceAllowed(resource.token)) return fail(error, "The library photo is unavailable.");
                auto recycled=provider::recycleWindows(io::path(resource.token));
                if(!recycled.succeeded) return fail(error,recycled.message);
            }
            return true;
        }
        return !fs::exists(io::path(id)) || fail(error,"The library photo is unavailable.");
    }
};
}
std::shared_ptr<PhotoLibrary> nativePhotoLibrary() { return std::make_shared<WindowsLibrary>(); }
}
