#include "AndroidPhotoHost.h"
#include <iiSDKCore/Core/Text/Text.h>
#include <iiSDKCore/Core/Time/Utc.h>
#include <random>
#include <stdexcept>

namespace iiPhotoLibrary {
namespace {
/// Scoped local references belong to the current worker. Do not detach a
/// Java-owned thread when the worker is called through the Activity.
class Frame final {
    JavaVM* vm_;
    bool attached_=false;
    bool pushed_=false;
public:
    JNIEnv* env=nullptr;
    explicit Frame(JavaVM* vm) : vm_(vm) {
        void* raw=nullptr;
        const auto status=vm_->GetEnv(&raw,JNI_VERSION_1_6);
        if(status==JNI_EDETACHED) {
            if(vm_->functions->AttachCurrentThread(vm_,&raw,nullptr)!=JNI_OK) return;
            attached_=true;
        } else if(status!=JNI_OK) return;
        env=static_cast<JNIEnv*>(raw);
        pushed_=env && !env->PushLocalFrame(32);
        if(!pushed_) {
            if(env && env->ExceptionCheck()) env->ExceptionClear();
            env=nullptr;
        }
    }
    Frame(const Frame&)=delete;
    ~Frame() {
        if(pushed_) {
            if(env->ExceptionCheck()) env->ExceptionClear();
            env->PopLocalFrame(nullptr);
        }
        if(attached_) vm_->DetachCurrentThread();
    }
    /// Use UTF-16 JNI primitives for full Unicode, including embedded nulls.
    jstring java(std::string_view bytes) const {
        auto utf16=ii::core::to_utf16(bytes);
        if(!utf16 || utf16->size()>INT32_MAX) return nullptr;
        return env->NewString(reinterpret_cast<const jchar*>(utf16->data()),jsize(utf16->size()));
    }
    std::string text(jstring value) const {
        if(!value || env->ExceptionCheck()) return {};
        const auto count=env->GetStringLength(value);
        auto chars=env->GetStringChars(value,nullptr);
        if(!chars) return {};
        auto result=ii::core::to_utf8({reinterpret_cast<const char16_t*>(chars),std::size_t(count)});
        env->ReleaseStringChars(value,chars);
        return result.value_or("");
    }
};
class AndroidLibrary final : public PhotoLibrary {
    JavaVM* vm_=nullptr;
    jobject activity_=nullptr;
    jclass bridge_=nullptr;
    std::function<void(std::function<void()>)> request_;
    std::string session_;
    /// Session cancellation is scoped to one host. A bridge failure yields
    /// no contents and can never be interpreted as an empty complete scan.
    ii::json::Object run(ii::json::Object request,std::string* error) const {
        const auto failed=[&](){ if(error) *error="The system gallery is unavailable."; return ii::json::Object{}; };
        Frame frame(vm_);
        auto env=frame.env;
        if(!env) return failed();
        request["session"]=session_;
        const auto method=env->GetStaticMethodID(bridge_,"execute","(Landroid/content/Context;Ljava/lang/String;)Ljava/lang/String;");
        if(!method) return failed();
        auto payload=frame.java(ii::json::serialize(request));
        if(!payload) return failed();
        auto reply=static_cast<jstring>(env->CallStaticObjectMethod(bridge_,method,activity_,payload));
        auto parsed=ii::json::read_document(frame.text(reply),{.input_bytes=128*1024*1024,.items=2500000});
        if(!parsed || !parsed->is_object()) return failed();
        auto data=parsed->object();
        if(!data.field("ok").flag()) {
            if(error) *error=data.field("error").text("The gallery operation failed.");
            return {};
        }
        return data;
    }
public:
    AndroidLibrary(JNIEnv* env,jobject activity,std::function<void(std::function<void()>)> request)
        :request_(std::move(request)) {
        std::random_device entropy;
        session_=ii::core::uuid_v4(entropy);
        if(!activity || !env || env->GetJavaVM(&vm_)!=JNI_OK)
            throw std::invalid_argument("A live Android activity is required");
        auto local=env->FindClass("com/iisacc/iiphotolibrary/PhotoLibrary");
        if(local) {
            bridge_=static_cast<jclass>(env->NewGlobalRef(local));
            env->DeleteLocalRef(local);
            if(bridge_) activity_=env->NewGlobalRef(activity);
        }
        if(!activity_ || !bridge_) {
            if(env->ExceptionCheck()) env->ExceptionClear();
            if(bridge_) env->DeleteGlobalRef(bridge_);
            throw std::runtime_error("PhotoLibrary.java is unavailable");
        }
    }
    ~AndroidLibrary() override {
        Frame frame(vm_);
        if(frame.env) {
            frame.env->DeleteGlobalRef(bridge_);
            frame.env->DeleteGlobalRef(activity_);
        }
    }
    void cancel() override {
        Frame frame(vm_);
        if(auto env=frame.env) {
            auto method=env->GetStaticMethodID(bridge_,"cancelSession","(Ljava/lang/String;)V");
            if(method) if(auto id=frame.java(session_)) env->CallStaticVoidMethod(bridge_,method,id);
        }
    }
    std::string name() const override {return "System gallery";}
    Access access() const override {
        Frame frame(vm_);
        auto env=frame.env;
        if(!env) return Access::Denied;
        auto method=env->GetStaticMethodID(bridge_,"access","(Landroid/content/Context;)Ljava/lang/String;");
        if(!method) return Access::Denied;
        auto data=frame.text(static_cast<jstring>(env->CallStaticObjectMethod(bridge_,method,activity_)));
        return data=="full"?Access::Full:data=="limited"?Access::Limited:Access::Denied;
    }
    void authorize(std::function<void()> finished) override {
        if(request_) request_(std::move(finished));
        else if(finished) finished();
    }
    Snapshot scan(std::string *error) override {
        const auto result = run({{"action", "scan"}}, error); Snapshot snapshot;
        snapshot.complete = result.field("complete").flag();
        snapshot.revision = result.field("revision").text();
        for (const auto &value : result.field("assets").array()) {
            const auto row = value.object(); Asset asset;
            asset.identifier = row.field("identifier").text(); asset.name = row.field("name").text();
            asset.stamp = row.field("stamp").text(); asset.media = row.field("media").text();
            if(auto when=ii::core::parse_integer(row.field("created").text())) asset.created=ii::core::iso_utc(*when);
            for (const auto &resourceValue : row.field("resources").array()) {
                const auto resource = resourceValue.object(); asset.resources.push_back({resource.field("token").text(), resource.field("name").text(), resource.field("role").text()});
            }
            snapshot.assets.push_back(asset);
        }
        return snapshot;
    }
    bool preview(const std::string &id, const std::string &path, std::string *error) override {
        return run({{"action", "preview"}, {"identifier", id}, {"path", path}}, error).field("ok").flag();
    }
    bool exportResource(const std::string &, const std::string &token, const std::string &path, std::string *error) override {
        return run({{"action", "export"}, {"token", token}, {"path", path}}, error).field("ok").flag();
    }
    std::string import(const ii::json::Object &record, const std::vector<std::string> &paths, std::string *error) override {
        return run({{"action", "import"}, {"record", record}, {"paths", ii::json::Array(paths.begin(),paths.end())}}, error).field("identifier").text();
    }
    bool trash(const std::string &id, std::string *error) override { return run({{"action", "trash"}, {"identifier", id}}, error).field("ok").flag(); }
};
}
std::shared_ptr<PhotoLibrary> androidPhotoLibrary(JNIEnv* env,jobject activity,
                                               std::function<void(std::function<void()>)> requestAccess) {
    return std::make_shared<AndroidLibrary>(env,activity,std::move(requestAccess));
}
}
