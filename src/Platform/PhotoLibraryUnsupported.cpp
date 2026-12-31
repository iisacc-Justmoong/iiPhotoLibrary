#include <iiPhotoLibrary/PhotoLibrary.h>
namespace iiPhotoLibrary {
namespace {
class UnsupportedLibrary final : public PhotoLibrary {
public:
    std::string name() const override { return "Photo storage"; }
    Access access() const override { return Access::Unsupported; }
    void authorize(std::function<void()> finished) override { finished(); }
    Snapshot scan(std::string *) override { return {}; }
    bool preview(const std::string &, const std::string &, std::string *) override { return false; }
    bool exportResource(const std::string &, const std::string &, const std::string &, std::string *) override { return false; }
    std::string import(const ii::json::Object &, const std::vector<std::string> &, std::string *) override { return {}; }
    bool trash(const std::string &, std::string *) override { return false; }
};
}
std::shared_ptr<PhotoLibrary> nativePhotoLibrary() { return std::make_shared<UnsupportedLibrary>(); }
}
