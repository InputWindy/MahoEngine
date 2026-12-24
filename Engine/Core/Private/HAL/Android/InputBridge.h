#pragma once

#include "../MobileWindow.h"
#include <Core/HAL/Input.h>
#include <android/input.h>
#include <android/native_activity.h>
#include <atomic>
#include <map>

namespace Maho::HAL::Detail
{
struct FAndroidWindowSource : FMobileWindowSource
{
    explicit FAndroidWindowSource(ANativeActivity* activity) : Activity(activity), VM(activity->vm) {}
    ANativeActivity* const Activity;
    JavaVM* const VM;
    double Scale = 1;
    int Buttons = 0, Accent = 0;
    std::uint64_t InputSession = 0; // glue thread only
    std::atomic<bool> Editing = false;

    std::mutex PadMutex;
    bool ReadPads = false;
    struct FPadSample
    {
        FGamepadState State{};
        std::uint32_t Hat = 0;
        bool LeftTrigger = false, RightTrigger = false;
    };
    std::map<int, FPadSample> Pads;
};

FAndroidWindowSource* AndroidSource() noexcept;
bool PadEvent(FAndroidWindowSource& source, const AInputEvent* event) noexcept;

// The Activity owns the Java peer. Never store the UI thread's JNIEnv, keep a
// JNI local ref across calls, or wait for the UI queue from native teardown.
class FJavaInput
{
public:
    explicit FJavaInput(ANativeActivity* activity) noexcept : VM(activity->vm)
    {
        const auto status = VM->GetEnv(reinterpret_cast<void**>(&Env), JNI_VERSION_1_6);
        if (status == JNI_EDETACHED)
        {
            if (VM->AttachCurrentThread(&Env, nullptr) != JNI_OK) return;
            Attached = true;
        }
        else if (status != JNI_OK) return;
        if (Env->ExceptionCheck()) return;
        if (Env->PushLocalFrame(16) != JNI_OK)
        {
            Env->ExceptionClear();
            return;
        }
        Frame = true;
        auto type = Env->GetObjectClass(activity->clazz);
        if (!type) return;
        auto field = Env->GetFieldID(type, "mahoInput", "Lorg/maho/hal/MahoInput;");
        if (!field) return;
        Object = Env->GetObjectField(activity->clazz, field);
        if (Object) Class = Env->GetObjectClass(Object);
    }

    ~FJavaInput()
    {
        if (Frame)
        {
            if (Env->ExceptionCheck()) Env->ExceptionClear();
            Env->PopLocalFrame(nullptr);
        }
        if (Attached) VM->DetachCurrentThread();
    }
    FJavaInput(const FJavaInput&) = delete;
    FJavaInput& operator=(const FJavaInput&) = delete;

    jmethodID Method(const char* name, const char* signature) const noexcept
    {
        return Class && !Env->ExceptionCheck() ? Env->GetMethodID(Class, name, signature) : nullptr;
    }
    bool Good() const noexcept { return Class && !Env->ExceptionCheck(); }
    JNIEnv* Env = nullptr;
    jobject Object = nullptr;
    jclass Class = nullptr;
private:
    JavaVM* VM;
    bool Attached = false, Frame = false;
};
} // namespace Maho::HAL::Detail
