#include <iiPhotoLibrary/PhotoLibrary.h>
#include <iiFileProviderNativeDevice.h>
#include <FileDigest.h>
#include <chrono>
#include <mutex>
#include <charconv>
#include <map>
#include <cmath>
#include <atomic>
#import <Foundation/Foundation.h>
#import <Photos/Photos.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#if TARGET_OS_IPHONE
#import <UIKit/UIKit.h>
#else
#import <AppKit/AppKit.h>
#endif

namespace iiPhotoLibrary {
namespace {
/// PhotoKit owns the Objective-C values. Borrowed bytes are copied immediately.
std::string utf8(NSString* string) { return std::string(string.UTF8String ?: ""); }
NSString* nativeText(const std::string& text) { return [[NSString alloc] initWithBytes:text.data() length:text.size() encoding:NSUTF8StringEncoding]; }
NSISO8601DateFormatter* timestamps() {
    NSISO8601DateFormatter* formatter = [NSISO8601DateFormatter new];
    formatter.formatOptions = NSISO8601DateFormatWithInternetDateTime | NSISO8601DateFormatWithFractionalSeconds;
    return formatter;
}

#if TARGET_OS_IPHONE
using PlatformImage = UIImage;
#else
using PlatformImage = NSImage;
#endif
bool failure(std::string *error, NSString *message) {
    if (error) *error = utf8(message ?: @"The photo library operation failed."); return false;
}
PHAsset *findAsset(const std::string &identifier) {
    return [PHAsset fetchAssetsWithLocalIdentifiers:@[nativeText(identifier)] options:nil].firstObject;
}
NSString *resourceName(PHAssetResource *resource) {
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 270000 || __IPHONE_OS_VERSION_MAX_ALLOWED >= 270000
    if (@available(macOS 27.0, iOS 27.0, *)) return resource.filename ?: @"photo";
#endif
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    return resource.originalFilename;
#pragma clang diagnostic pop
}
NSString *cloudString(PHCloudIdentifier *identifier) {
    if (@available(macOS 15.2, iOS 18.2, *)) return identifier.archivalStringValue;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    return identifier.stringValue;
#pragma clang diagnostic pop
}
PHCloudIdentifier *cloudIdentifier(NSString *string) {
    if (@available(macOS 15.2, iOS 18.2, *)) return [[PHCloudIdentifier alloc] initWithArchivalStringValue:string];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    return [[PHCloudIdentifier alloc] initWithStringValue:string];
#pragma clang diagnostic pop
}
struct NativeReply {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    NSError *__strong error = nil;
    NSString *__strong identifier = nil;
    NSData *__strong image = nil;
    bool success = false;
};
std::string role(PHAssetResourceType type) {
    switch (type) {
    case PHAssetResourceTypePhoto: return "photo";
    case PHAssetResourceTypeVideo: return "video";
    case PHAssetResourceTypePairedVideo: return "pairedVideo";
    case PHAssetResourceTypeAlternatePhoto: return "alternatePhoto";
    default: return {};
    }
}
PHAssetResourceType type(const std::string &role) {
    if (role == "video") return PHAssetResourceTypeVideo;
    if (role == "pairedVideo") return PHAssetResourceTypePairedVideo;
    if (role == "alternatePhoto") return PHAssetResourceTypeAlternatePhoto;
    return PHAssetResourceTypePhoto;
}
class AppleLibrary final : public PhotoLibrary {
    std::atomic_bool stopping{false};
    std::map<std::string, std::string> importedIdentifiers;
    bool indexed = false;
    bool wait(const std::shared_ptr<NativeReply> &reply, int timeoutMs = 0) const {
        const auto started=std::chrono::steady_clock::now();
        while (dispatch_semaphore_wait(reply->done, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC)))
            if (stopping || (timeoutMs > 0 && std::chrono::steady_clock::now()-started >= std::chrono::milliseconds(timeoutMs))) return false;
        return !stopping;
    }
public:
    void cancel() override { stopping = true; }
    std::string name() const override { return "Apple Photos"; }
    Access access() const override {
        switch ([PHPhotoLibrary authorizationStatusForAccessLevel:PHAccessLevelReadWrite]) {
        case PHAuthorizationStatusAuthorized: return Access::Full;
        case PHAuthorizationStatusLimited: return Access::Limited;
        case PHAuthorizationStatusNotDetermined: return Access::NotDetermined;
        default: return Access::Denied;
        }
    }
    void authorize(std::function<void()> finished) override {
        if (access() == Access::Denied || access() == Access::Limited) {
#if TARGET_OS_IPHONE
            [[UIApplication sharedApplication] openURL:[NSURL URLWithString:UIApplicationOpenSettingsURLString] options:@{} completionHandler:nil];
#else
            [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_Photos"]];
#endif
            finished(); return;
        }
        [PHPhotoLibrary requestAuthorizationForAccessLevel:PHAccessLevelReadWrite handler:^(PHAuthorizationStatus) {
            dispatch_async(dispatch_get_main_queue(), ^{ finished(); });
        }];
    }
    Snapshot scan(std::string *error) override {
        @autoreleasepool {
            Snapshot result;
            const auto permission = access();
            if (permission != Access::Full && permission != Access::Limited) { failure(error, @"Allow Society to access Photos in system settings."); return result; }
            PHFetchOptions *options = [PHFetchOptions new];
            options.includeHiddenAssets = YES; options.includeAllBurstAssets = YES;
            options.predicate = [NSPredicate predicateWithFormat:@"mediaType == %d OR mediaType == %d", PHAssetMediaTypeImage, PHAssetMediaTypeVideo];
            PHFetchResult<PHAsset *> *assets = [PHAsset fetchAssetsWithOptions:options];
            importedIdentifiers.clear(); indexed = false;
            for (NSUInteger start = 0; start < assets.count; start += 100) {
                if (stopping) { failure(error, @"The photo session ended."); return {}; }
                for (NSUInteger i = start; i < MIN(assets.count, start + 100); ++i) {
                    PHAsset *native = assets[i]; Asset asset;
                    asset.identifier = utf8(native.localIdentifier);
                    asset.media = native.mediaType == PHAssetMediaTypeVideo ? "video" : "photo";
                    asset.created = native.creationDate ? utf8([timestamps() stringFromDate:native.creationDate]) : std::string();
                    asset.stamp = std::to_string(std::llround(native.modificationDate.timeIntervalSince1970 * 1000))
                        + ':' + std::to_string(native.pixelWidth) + ':' + std::to_string(native.pixelHeight);
                    asset.favorite = native.favorite;
                    asset.screenshot = (native.mediaSubtypes & PHAssetMediaSubtypePhotoScreenshot) != 0;
                    asset.hidden = native.hidden;
                    NSArray<PHAssetResource *> *resources = [PHAssetResource assetResourcesForAsset:native];
                    for (NSUInteger index = 0; index < resources.count; ++index) {
                        PHAssetResource *resource = resources[index]; const auto resourceRole = role(resource.type);
                        if (resourceRole.empty()) continue;
                        asset.resources.push_back({std::to_string(index), utf8(resourceName(resource)), resourceRole});
                        const auto imported = importedPhotoId(asset.resources.back().name);
                        if (!imported.empty()) { importedIdentifiers[imported] = asset.identifier; asset.imported = true; }
                    }
                    if (!asset.resources.empty()) { asset.name = asset.resources.front().name; result.assets.push_back(asset); }
                }
            }
            result.complete = permission == Access::Full && access() == Access::Full;
            indexed = true;
            return result;
        }
    }
    bool resolveIdentifiers(Snapshot &snapshot, std::string *error) override {
        @autoreleasepool {
            if (@available(macOS 12.0, iOS 15.0, *)) {
                for (std::size_t start = 0; start < snapshot.assets.size(); start += 100) {
                    if (stopping) return failure(error, @"The photo session ended.");
                    const auto end = std::min(snapshot.assets.size(), start + 100);
                    NSMutableArray<NSString *> *identifiers = [NSMutableArray array];
                    for (auto i = start; i < end; ++i) [identifiers addObject:nativeText(snapshot.assets[i].identifier)];
                    NSDictionary<NSString *, PHCloudIdentifierMapping *> *cloud = [[PHPhotoLibrary sharedPhotoLibrary]
                        cloudIdentifierMappingsForLocalIdentifiers:identifiers];
                    for (auto i = start; i < end; ++i) {
                        auto &asset = snapshot.assets[i];
                        asset.cloudIdentifier = utf8(cloudString(cloud[nativeText(asset.identifier)].cloudIdentifier));
                    }
                }
            }
            return !stopping;
        }
    }
    bool preview(const std::string &identifier, const std::string &destination, std::string *error) override {
        @autoreleasepool {
            PHAsset *asset = findAsset(identifier); if (!asset) return failure(error, @"The photo is no longer accessible.");
            PHImageRequestOptions *options = [PHImageRequestOptions new];
            options.networkAccessAllowed = YES; options.synchronous = NO;
            options.deliveryMode = PHImageRequestOptionsDeliveryModeHighQualityFormat;
            options.resizeMode = PHImageRequestOptionsResizeModeExact;
            const auto reply = std::make_shared<NativeReply>();
            const auto request = [[PHImageManager defaultManager] requestImageForAsset:asset targetSize:CGSizeMake(1024, 1024)
                contentMode:PHImageContentModeAspectFit options:options resultHandler:^(PlatformImage *image, NSDictionary *info) {
                    if ([info[PHImageResultIsDegradedKey] boolValue]) return;
                    reply->error = info[PHImageErrorKey];
#if TARGET_OS_IPHONE
                    if (image) reply->image = UIImageJPEGRepresentation(image, 0.85);
#else
                    if (image) {
                        NSBitmapImageRep *bitmap = [NSBitmapImageRep imageRepWithData:image.TIFFRepresentation];
                        reply->image = [bitmap representationUsingType:NSBitmapImageFileTypeJPEG properties:@{NSImageCompressionFactor: @0.85}];
                    }
#endif
                    dispatch_semaphore_signal(reply->done);
                }];
            if (!wait(reply, 5000)) {
                [[PHImageManager defaultManager] cancelImageRequest:request];
                return failure(error, stopping ? @"The photo session ended." : @"The photo preview will retry on the next scan.");
            }
            if (!reply->image) return failure(error, reply->error.localizedDescription ?: @"The photo preview is not available yet.");
            try {
                iiFileProvider::native::File::write(destination,std::string_view(static_cast<const char*>(reply->image.bytes),reply->image.length));
            } catch (const std::exception& e) { return failure(error,nativeText(e.what())); }
            return true;
        }
    }
    bool exportResource(const std::string &identifier, const std::string &token, const std::string &destination, std::string *error) override {
        @autoreleasepool {
            PHAsset *asset = findAsset(identifier); if (!asset) return failure(error, @"The photo original is no longer accessible.");
            NSArray<PHAssetResource *> *resources = [PHAssetResource assetResourcesForAsset:asset];
            int index = -1;
            const auto parsed = std::from_chars(token.data(),token.data()+token.size(),index);
            const bool valid = parsed.ec == std::errc() && parsed.ptr == token.data()+token.size();
            if (!valid || index < 0 || NSUInteger(index) >= resources.count) return failure(error, @"The photo resource changed.");
            PHAssetResourceRequestOptions *options = [PHAssetResourceRequestOptions new];
            options.networkAccessAllowed = YES;
            struct Output { std::mutex mutex; iiFileProvider::native::Device file; bool cancelled = false, failed = false; };
            const auto output = std::make_shared<Output>(); const auto reply = std::make_shared<NativeReply>();
            try { output->file.open(destination,{.write=true,.exclusive=true,.noFollow=true}); }
            catch (const std::exception& e) { return failure(error,nativeText(e.what())); }
            const auto request = [[PHAssetResourceManager defaultManager] requestDataForAssetResource:resources[index] options:options
                dataReceivedHandler:^(NSData *data) {
                    std::lock_guard lock(output->mutex);
                    if (!output->cancelled && !output->failed)
                        try { output->failed = output->file.write(static_cast<const char *>(data.bytes), data.length) != std::int64_t(data.length); }
                        catch (...) { output->failed=true; }
                } completionHandler:^(NSError *e) { reply->error = e; dispatch_semaphore_signal(reply->done); }];
            const bool complete = wait(reply);
            if (!complete) [[PHAssetResourceManager defaultManager] cancelDataRequest:request];
            std::lock_guard lock(output->mutex); output->cancelled = true; try { output->file.close(); } catch (...) { output->failed=true; }
            if (!complete || output->failed) return failure(error, @"The photo transfer was interrupted.");
            return reply->error ? failure(error, reply->error.localizedDescription) : true;
        }
    }
    std::string import(const ii::json::Object &record, const std::vector<std::string> &paths, std::string *error) override {
        @autoreleasepool {
            const auto id = record.field("id").text(), cloud = record.field("cloud").text();
            const auto resources = record.field("resources").array();
            if (paths.empty() || paths.size() != resources.size()) { failure(error, @"The photo original is incomplete."); return {}; }
            const auto matchingOriginal = [&](const std::string &identifier) -> std::string {
                PHAsset *asset = findAsset(identifier);
                if (!asset) return {};
                NSArray<PHAssetResource *> *native = [PHAssetResource assetResourcesForAsset:asset]; int index = 0;
                int count = 0; for (PHAssetResource *resource in native) if (!role(resource.type).empty()) ++count;
                if (count != resources.size()) { failure(error, @"This native photo has a different resource set. Its existing original was preserved."); return {}; }
                for (NSUInteger i = 0; i < native.count; ++i) {
                    const auto nativeRole = role(native[i].type); if (nativeRole.empty()) continue;
                    if (index >= resources.size() || resources[index].object().field("role") != nativeRole) break;
                    try {
                        iiFileProvider::native::TemporaryDirectory directory(std::filesystem::path(paths.front()).parent_path());
                        if (!directory.isValid()) return {};
                        const auto path=(directory.path()/"original").string();
                        if (!exportResource(identifier, std::to_string(i), path, error)) return {};
                        if (iiFileProvider::native::sha256File(path)!=resources[index].field("hash").text()) break;
                    } catch (const std::exception& e) { failure(error,nativeText(e.what())); return {}; }
                    ++index;
                }
                if (index == resources.size()) return identifier;
                failure(error, @"This photo has a different native original. Its existing original was preserved."); return {};
            };
            if (!cloud.empty()) {
                if (@available(macOS 12.0, iOS 15.0, *)) {
                    PHCloudIdentifier *identifier = cloudIdentifier(nativeText(cloud));
                    PHLocalIdentifierMapping *mapping = identifier ? [[PHPhotoLibrary sharedPhotoLibrary] localIdentifierMappingsForCloudIdentifiers:@[identifier]][identifier] : nil;
                    if (mapping.localIdentifier && findAsset(utf8(mapping.localIdentifier))) return matchingOriginal(utf8(mapping.localIdentifier));
                }
            }
            // Recover a completed PhotoKit import after an app crash, including
            // assets that have since arrived through iCloud on another device.
            if (!indexed) { scan(error); if (error && !error->empty()) return {}; }
            const auto existing = importedIdentifiers.contains(id) ? importedIdentifiers.at(id) : std::string();
            if (!existing.empty() && findAsset(existing)) return matchingOriginal(existing);
            NSMutableArray<NSNumber *> *types = [NSMutableArray array];
            for (const auto &value : resources) [types addObject:@(type(value.object().field("role").text()))];
            if (![PHAssetCreationRequest supportsAssetResourceTypes:types]) { failure(error, @"Apple Photos cannot import this resource combination."); return {}; }
            const auto reply = std::make_shared<NativeReply>();
            [[PHPhotoLibrary sharedPhotoLibrary] performChanges:^{
                PHAssetCreationRequest *request = [PHAssetCreationRequest creationRequestForAsset];
                NSDate* date=[timestamps() dateFromString:nativeText(record.field("created").text())];
                if (date) request.creationDate=date;
                for (int i = 0; i < resources.size(); ++i) {
                    const auto resource = resources[i].object(); PHAssetResourceCreationOptions *creation = [PHAssetResourceCreationOptions new];
                    creation.shouldMoveFile = NO;
                    creation.originalFilename = nativeText(importedResourceName(id, i, resource.field("name").text()));
                    const auto extension = utf8(nativeText(resource.field("name").text()).pathExtension);
                    creation.uniformTypeIdentifier = [UTType typeWithFilenameExtension:nativeText(extension)].identifier;
                    [request addResourceWithType:type(resource.field("role").text()) fileURL:[NSURL fileURLWithPath:nativeText(paths[i])] options:creation];
                }
                reply->identifier = request.placeholderForCreatedAsset.localIdentifier;
            } completionHandler:^(BOOL success, NSError *error) { reply->success = success; reply->error = error; dispatch_semaphore_signal(reply->done); }];
            if (!wait(reply)) { failure(error, @"The photo import was interrupted."); return {}; }
            if (!reply->success) { failure(error, reply->error.localizedDescription); return {}; }
            const auto identifier = utf8(reply->identifier);
            importedIdentifiers[id] = identifier; return identifier;
        }
    }
    bool trash(const std::string &identifier, std::string *error) override {
        @autoreleasepool {
            PHAsset *asset = findAsset(identifier); if (!asset) return true;
            const auto reply = std::make_shared<NativeReply>();
            [[PHPhotoLibrary sharedPhotoLibrary] performChanges:^{ [PHAssetChangeRequest deleteAssets:@[asset]]; }
                completionHandler:^(BOOL success, NSError *error) { reply->success = success; reply->error = error; dispatch_semaphore_signal(reply->done); }];
            if (!wait(reply)) return failure(error, @"The photo trash operation was interrupted.");
            return reply->success || failure(error, reply->error.localizedDescription);
        }
    }
};
}
std::shared_ptr<PhotoLibrary> nativePhotoLibrary() { return std::make_shared<AppleLibrary>(); }
}
