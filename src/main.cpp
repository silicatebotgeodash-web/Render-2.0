#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include "Recorder.hpp"

using namespace geode::prelude;

static EGLBoolean swapHook(EGLDisplay display, EGLSurface surface) {
    if (Recorder::get().recording()) {
        EGLint w = 0, h = 0;
        GLint framebuffer = 0;
        eglQuerySurface(display, surface, EGL_WIDTH, &w);
        eglQuerySurface(display, surface, EGL_HEIGHT, &h);
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
        if (framebuffer == 0 && w > 0 && h > 0) Recorder::get().capture(w, h);
    }
    return eglSwapBuffers(display, surface);
}

$execute {
    auto hook = Mod::get()->hook(reinterpret_cast<void*>(&eglSwapBuffers), &swapHook, "eglSwapBuffers");
    if (!hook) log::error("Hook gagal: {}", hook.unwrapErr());
}

static void openPanel() {
    auto& r = Recorder::get();
    if (!r.recording()) {
        createQuickPopup("Render Studio", r.status(), "Tutup", "Rekam", [](auto, bool yes) {
            if (!yes) return;
            std::string message;
            bool ok = Recorder::get().start(message);
            Notification::create(message, ok ? NotificationIcon::Success : NotificationIcon::Error)->show();
        });
    } else {
        createQuickPopup("Render Studio", r.status(), r.paused() ? "Lanjut" : "Jeda", "Stop", [](auto, bool stop) {
            if (stop) Recorder::get().stop();
            else Recorder::get().togglePause();
        });
    }
}

template <class T>
static void addButton(T* self, CCObject* target, SEL_MenuHandler callback) {
    auto menu = CCMenu::create();
    auto sprite = ButtonSprite::create("REC");
    sprite->setScale(.6f);
    menu->addChild(CCMenuItemSpriteExtra::create(sprite, target, callback));
    menu->setPosition({35.f, CCDirector::get()->getWinSize().height - 25.f});
    self->addChild(menu, 100);
}

class $modify(StudioMenu, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        addButton(this, this, menu_selector(StudioMenu::onStudio));
        return true;
    }
    void onStudio(CCObject*) { openPanel(); }
};

class $modify(StudioPause, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        addButton(this, this, menu_selector(StudioPause::onStudio));
    }
    void onStudio(CCObject*) { openPanel(); }
};
