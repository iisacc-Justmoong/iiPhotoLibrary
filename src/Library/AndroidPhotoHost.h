#pragma once
#if defined(__ANDROID__)
#include "PhotoLibrary.h"
#include <jni.h>

namespace iiPhotoLibrary {
/// Create on the Activity thread with its class loader. The adapter retains
/// global references to this activity and its MediaStore bridge until the
/// host cancels and releases it. The host dispatches permission callbacks on
/// its UI loop and completes them, including on denial or Activity teardown.
/// No authorization or content access occurs during construction.
IIPHOTOLIBRARY_EXPORT std::shared_ptr<PhotoLibrary> androidPhotoLibrary(
    JNIEnv* env,jobject activity,std::function<void(std::function<void()>)> requestAccess);
}
#endif
