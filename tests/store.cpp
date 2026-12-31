#include <iiPhotoLibrary/PhotoStore.h>
#include <FileOperations.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiVisualCodec/ImageCodec.h>
#include <stdexcept>

namespace {
using namespace iiPhotoLibrary;
namespace io=iiFileProvider::fsio;
using iiFileProvider::native::File;
using ii::json::Object;
void require(bool state,const std::string& error) {
    if(!state) throw std::runtime_error(error);
}
/// Deterministic native source. Ordinary refresh, sharing and deletion must
/// never write to or enumerate the system library.
class Source final : public PhotoLibrary {
public:
    int scans=0;
    int writes=0;
    std::string name() const override { return "Offline"; }
    Access access() const override { return Access::Full; }
    void authorize(std::function<void()> done) override { done(); }
    Snapshot scan(std::string*) override { ++scans; return {{},true,"snapshot"}; }
    bool preview(const std::string&,const std::string&,std::string*) override { return false; }
    bool exportResource(const std::string&,const std::string&,const std::string&,std::string*) override { return false; }
    std::string import(const Object&,const std::vector<std::string>&,std::string*) override { ++writes; return {}; }
    bool trash(const std::string&,std::string*) override { ++writes; return false; }
};
}
/// Only CTest's private build directory is touched. All storage is discarded
/// when this isolated run exits, even if an assertion throws.
int main(int argc,char** argv) {
    if(argc!=2) return 2;
    iiFileProvider::native::TemporaryDirectory work(argv[1]);
    auto drive=iiSocietyContainer::SocietyDrive::createAt(work.path());
    if(!drive) throw std::runtime_error(drive.error());
    auto source=std::make_shared<Source>();
    PhotoStore store(io::text(drive->root),source);
    require(store.open() && store.refresh(),store.errorString());
    require(store.catalog().empty() && !source->scans,"read an external library");
    const auto image=work.path()/"file 이름.png";
    const std::uint8_t rgba[]={0,128,255,255};
    const auto png=ii::image::encode_png({1,1,ii::image::PixelFormat::rgba8,4,rgba});
    require(png.has_value(),"could not prepare image");
    File::create(image,std::string_view(reinterpret_cast<const char*>(png->data()),png->size()));
    require(store.addFiles({io::text(image)}) && store.refresh(),store.errorString());
    const auto rows=store.catalog();
    require(rows.size()==1,"missing local alias");
    const auto record=rows.front().object();
    const auto id=record.field("id").text();
    require(PhotoStore::validRecord(record) && store.hasOriginal(id),"invalid photo record");
    auto unsafe=record;
    unsafe["token"]="private";
    require(!PhotoStore::validRecord(unsafe),"leaked device-only token");
    require(!store.command({{"id",id},{"action","prepare"},{"lease","invalid"}}).field("ok").flag(),"bad lease");
    const auto path=io::path(store.resourcePath(id,0));
    require(File::read(path)==File::read(image),"changed original");
    require(io::ordinary(io::path(store.previewPath(id))),"missing preview");
    const std::string lease="a13a3053-c829-41b2-9616-cc522ea4b26b";
    require(store.command({{"id",id},{"action","prepare"},{"lease",lease}}).field("ok").flag(),store.errorString());
    Object request{{"id",id},{"action","read"},{"lease",lease},{"resource",0},{"offset","0"}};
    const auto content=store.command(request);
    require(ii::core::decode_base64(content.field("data").text())==File::read(image),"bad chunk");
    require(File::remove(path),"remove test copy");
    request["action"]="begin";
    require(store.command(request).field("offset").text()=="0","failed to begin");
    request["action"]="chunk";
    request["data"]=content.field("data");
    require(store.command(request).field("ok").flag(),"failed to stage");
    require(store.command(request).field("ok").flag(),"identical retry failed");
    request["data"]="YWJj";
    require(!store.command(request).field("ok").flag(),"conflicting retry accepted");
    request["action"]="commit";
    require(store.command(request).field("ok").flag() && File::read(path)==File::read(image),"partial publication");
    require(store.duplicate(id) && store.catalog().size()==2,"duplicate lost its alias");
    PhotoStore reopened(io::text(drive->root),source);
    require(reopened.open() && reopened.hasOriginal(id),reopened.errorString());
    require(reopened.trash(id) && !reopened.hasOriginal(id),"trash");
    require(File::read(path)==File::read(image) && !source->writes && !source->scans,"touched originals");
    require(reopened.importLibrary() && source->scans==1 && !source->writes,"explicit import");
}
