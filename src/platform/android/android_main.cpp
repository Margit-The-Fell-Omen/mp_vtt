#include "app/Application.h"
#include "platform/Platform.h"
#include "platform/android/AndroidStorage.h"

#include <backends/imgui_impl_android.h>
#include <imgui.h>

#include <android_native_app_glue.h>
#include <jni.h>

#include <cstdint>

namespace {

android_app* g_app = nullptr;
ab::Application* g_application = nullptr;
bool g_initialized = false;

struct ScopedJniEnv {
    JavaVM* vm = nullptr;
    JNIEnv* env = nullptr;
    bool attached = false;

    ScopedJniEnv() {
        if (!g_app || !g_app->activity || !g_app->activity->vm) {
            return;
        }
        vm = g_app->activity->vm;
        JNIEnv* local = nullptr;
        const jint result =
            vm->GetEnv(reinterpret_cast<void**>(&local), JNI_VERSION_1_6);
        if (result == JNI_OK) {
            env = local;
        } else if (result == JNI_EDETACHED) {
            if (vm->AttachCurrentThread(&local, nullptr) == JNI_OK) {
                env = local;
                attached = true;
            }
        }
    }

    ~ScopedJniEnv() {
        if (attached && vm) {
            vm->DetachCurrentThread();
        }
    }

    explicit operator bool() const { return env != nullptr; }
};

void clearException(JNIEnv* env) {
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
}

jmethodID findMethod(JNIEnv* env, jclass clazz, const char* name,
                     const char* signature) {
    jmethodID method = env->GetMethodID(clazz, name, signature);
    if (!method) {
        clearException(env);
    }
    return method;
}

int callKeyboardMethod(const char* name) {
    ScopedJniEnv scope;
    if (!scope || !g_app || !g_app->activity || !g_app->activity->clazz) {
        return -1;
    }
    JNIEnv* env = scope.env;
    jclass clazz = env->GetObjectClass(g_app->activity->clazz);
    if (!clazz) {
        clearException(env);
        return -2;
    }
    jmethodID method = findMethod(env, clazz, name, "()V");
    if (!method) {
        env->DeleteLocalRef(clazz);
        return -3;
    }
    env->CallVoidMethod(g_app->activity->clazz, method);
    clearException(env);
    env->DeleteLocalRef(clazz);
    return 0;
}

int showSoftKeyboardInput() {
    return callKeyboardMethod("showSoftInput");
}

int hideSoftKeyboardInput() {
    return callKeyboardMethod("hideSoftInput");
}

int pollUnicodeChars() {
    ScopedJniEnv scope;
    if (!scope || !g_app || !g_app->activity || !g_app->activity->clazz) {
        return -1;
    }
    JNIEnv* env = scope.env;
    jclass clazz = env->GetObjectClass(g_app->activity->clazz);
    if (!clazz) {
        clearException(env);
        return -2;
    }
    jmethodID method = findMethod(env, clazz, "pollUnicodeChar", "()I");
    if (!method) {
        env->DeleteLocalRef(clazz);
        return -3;
    }
    ImGuiIO& io = ImGui::GetIO();
    jint character = 0;
    while ((character = env->CallIntMethod(g_app->activity->clazz, method)) !=
           0) {
        io.AddInputCharacter(static_cast<unsigned int>(character));
    }
    clearException(env);
    env->DeleteLocalRef(clazz);
    return 0;
}

void handleAppCmd(android_app* app, int32_t command) {
    switch (command) {
        case APP_CMD_INIT_WINDOW:
            if (app->window && g_application && !g_initialized) {
                ab::platform::setAndroidDataDir(
                    app->activity->internalDataPath);
                ab::platform::setAndroidActivity(app->activity);
                g_initialized =
                    g_application->initAndroid(app->window);
            }
            break;
        case APP_CMD_TERM_WINDOW:
            if (g_initialized && g_application) {
                g_application->shutdownAndroid();
                g_initialized = false;
            }
            break;
        case APP_CMD_GAINED_FOCUS:
        case APP_CMD_LOST_FOCUS:
        case APP_CMD_SAVE_STATE:
        default:
            break;
    }
}

int32_t handleInputEvent(android_app*, AInputEvent* event) {
    return ImGui_ImplAndroid_HandleInputEvent(event);
}

}  // namespace

void android_main(android_app* app) {
    app->onAppCmd = handleAppCmd;
    app->onInputEvent = handleInputEvent;
    g_app = app;
    ab::platform::setAndroidActivity(app->activity);

    ab::Application application;
    g_application = &application;

    bool wantTextInputLast = false;
    while (true) {
        int events = 0;
        android_poll_source* source = nullptr;
        while (ALooper_pollOnce(g_initialized ? 0 : -1, nullptr, &events,
                                reinterpret_cast<void**>(&source)) >= 0) {
            if (source) {
                source->process(app, source);
            }
            if (app->destroyRequested != 0) {
                if (g_initialized) {
                    application.shutdownAndroid();
                    g_initialized = false;
                }
                g_application = nullptr;
                g_app = nullptr;
                return;
            }
        }

        if (!g_initialized) {
            continue;
        }

        pollUnicodeChars();
        ImGuiIO& io = ImGui::GetIO();
        if (io.WantTextInput && !wantTextInputLast) {
            showSoftKeyboardInput();
        } else if (!io.WantTextInput && wantTextInputLast) {
            hideSoftKeyboardInput();
        }
        wantTextInputLast = io.WantTextInput;

        application.frameAndroid();
    }
}
