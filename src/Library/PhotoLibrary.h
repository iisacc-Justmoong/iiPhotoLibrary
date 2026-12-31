#pragma once
#include "PhotoLibraryExport.h"
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <functional>
#include <memory>

namespace iiPhotoLibrary {
enum class Access { Unsupported, NotDetermined, Denied, Limited, Full };
struct Resource {
    std::string token, name, role; // Native tokens never leave this device.
};
struct Asset {
    std::string identifier, cloudIdentifier, stamp, name, media;
    std::string created; // ISO 8601 UTC timestamp with millisecond precision.
    bool favorite = false;
    std::vector<Resource> resources;
    bool screenshot = false, imported = false, hidden = false, deleted = false;
};
struct Snapshot {
    std::vector<Asset> assets;
    // Restricted access or an interrupted query is never evidence of deletion.
    bool complete = false;
    std::string revision;
};

// All I/O methods run on the photo worker. Authorization runs on the GUI thread.
// Native originals remain owned by the OS library. PhotoStore reads selected
// originals into its container and never calls import/trash; those low-level
// mutations remain available to consumers that explicitly request OS changes.
class IIPHOTOLIBRARY_EXPORT PhotoLibrary {
public:
    virtual ~PhotoLibrary() = default;
    virtual std::string name() const = 0;
    virtual Access access() const = 0;
    virtual void authorize(std::function<void()> finished) = 0;
    virtual void cancel() {} // Retire outstanding native reads during handoff.
    virtual Snapshot scan(std::string *error) = 0;
    // Resolve slow cross-device identities only after local gallery previews are published.
    virtual bool resolveIdentifiers(Snapshot &, std::string *) { return true; }
    virtual bool preview(const std::string &identifier, const std::string &destination, std::string *error) = 0;
    virtual bool exportResource(const std::string &identifier, const std::string &token,
                                const std::string &destination, std::string *error) = 0;
    virtual std::string import(const ii::json::Object &record, const std::vector<std::string> &resources, std::string *error) = 0;
    virtual bool trash(const std::string &identifier, std::string *error) = 0;
};
// Returns a caller-owned native adapter without requesting authorization or
// scanning the user's library. Its I/O and authorization follow the contract
// of PhotoLibrary above.
IIPHOTOLIBRARY_EXPORT std::shared_ptr<PhotoLibrary> nativePhotoLibrary();
// Constructs a portable imported-resource name; the supplied id and index are
// carried into the name, and unsafe filename characters are replaced.
IIPHOTOLIBRARY_EXPORT std::string importedResourceName(const std::string &id, int index, const std::string &name);
// Recovers an imported photo's 64-digit hexadecimal id, or an empty string
// when the name is not a valid imported-resource name. No files are accessed.
IIPHOTOLIBRARY_EXPORT std::string importedPhotoId(const std::string &name);
// Returns the stable, untranslated access token used by the presentation
// bridge. Unknown values produce "unsupported"; this call has no side effects.
IIPHOTOLIBRARY_EXPORT std::string accessName(Access access);
}
