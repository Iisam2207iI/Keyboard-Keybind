// Keyboard Keybind by GDMilkyReal
//
// Sends the keys typed on the phone's on-screen keyboard to Geode as normal
// key presses (so every keybind setting of every mod reacts to them) and shows
// the keybinds of all mods in one list where they can be changed.

#include <Geode/Geode.hpp>
#include <Geode/loader/GameEvent.hpp>
#include <Geode/loader/SettingV3.hpp>
#include <Geode/modify/CCIMEDispatcher.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/CCTouchDispatcher.hpp>
#include <Geode/ui/Button.hpp>
#include <Geode/ui/Label.hpp>
#include <Geode/ui/NineSlice.hpp>
#include <Geode/ui/OverlayManager.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/ScrollLayer.hpp>
#include <Geode/utils/Keyboard.hpp>

#include <algorithm>
#include <chrono>
#include <functional>
#include <string>
#include <thread>
#include <vector>

using namespace geode::prelude;

// ---------------------------------------------------------------------------
// state
// ---------------------------------------------------------------------------
static bool g_kbOn = false;                           // the phone keyboard is opened by this mod
static std::function<void(enumKeyCodes)> g_capture;   // set while the list waits for a key
static CCSprite* g_kbBtn = nullptr;
static CCSprite* g_listBtn = nullptr;
static bool g_inLevel = false;
static bool g_hadDelegate = false;
static int g_touchId = -1;
static int g_touchBtn = 0; // 1 = keyboard button, 2 = list button

class KBPopup;
static KBPopup* g_popup = nullptr;

static void applyButtons();
static void openList();

// ---------------------------------------------------------------------------
// keys
// ---------------------------------------------------------------------------
static double nowSeconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

static void postKey(enumKeyCodes key, KeyboardInputData::Action action) {
    KeyboardInputData data(key, action, KeyboardInputData::Native{0, 0}, nowSeconds(), KeyboardModifier::None);
    KeyboardInputEvent().send(data);
}

// The phone keyboard has no "key up", so a key is a short press + release.
static void tapKey(enumKeyCodes key) {
    postKey(key, KeyboardInputData::Action::Press);
    std::thread([key] {
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        queueInMainThread([key] {
            postKey(key, KeyboardInputData::Action::Release);
        });
    }).detach();
}

static enumKeyCodes keyForChar(char c) {
    if (c >= 'a' && c <= 'z') return static_cast<enumKeyCodes>(static_cast<int>(KEY_A) + (c - 'a'));
    if (c >= 'A' && c <= 'Z') return static_cast<enumKeyCodes>(static_cast<int>(KEY_A) + (c - 'A'));
    if (c >= '0' && c <= '9') return static_cast<enumKeyCodes>(static_cast<int>(KEY_Zero) + (c - '0'));
    switch (c) {
        case ' ': return KEY_Space;
        case '\n': case '\r': return KEY_Enter;
        case '\t': return KEY_Tab;
        case ',': return KEY_OEMComma;
        case '.': return KEY_OEMPeriod;
        case '-': return KEY_OEMMinus;
        case '=': return KEY_OEMPlus;
        case ';': return KEY_Semicolon;
        case '\'': return KEY_Apostrophe;
        case '/': return KEY_Slash;
        case '[': return KEY_LeftBracket;
        case ']': return KEY_RightBracket;
        case '\\': return KEY_Backslash;
        case '`': return KEY_GraveAccent;
        default: return KEY_None;
    }
}

static void handleKey(enumKeyCodes key) {
    if (key == KEY_None) return;
    if (g_capture) {
        auto cb = std::move(g_capture);
        g_capture = nullptr;
        cb(key);
        return;
    }
    tapKey(key);
}

static bool imeHasDelegate() {
    auto ime = CCIMEDispatcher::sharedDispatcher();
    return ime && ime->hasDelegate();
}

static void setKeyboard(bool on) {
    g_kbOn = on;
    if (auto view = CCEGLView::get()) {
        view->setIMEKeyboardState(on);
    }
    applyButtons();
}

// ---------------------------------------------------------------------------
// keybind list
// ---------------------------------------------------------------------------
static std::string bindText(Mod* mod, std::string const& key) {
    auto binds = mod->getSettingValue<std::vector<Keybind>>(key);
    if (binds.empty()) return "None";
    std::string out;
    for (auto const& k : binds) {
        if (!out.empty()) out += ", ";
        out += k.toString();
    }
    return out;
}

static void setBinds(Mod* mod, std::string const& key, std::vector<Keybind> binds) {
    if (auto setting = cast::typeinfo_pointer_cast<KeybindSettingV3>(mod->getSetting(key))) {
        setting->setValue(std::move(binds));
    }
}

static void fitLabel(Label* label, float baseScale, float maxWidth) {
    label->setScale(baseScale);
    float w = label->getContentSize().width * baseScale;
    if (w > maxWidth && w > 0.f) {
        label->setScale(baseScale * maxWidth / w);
    }
}

class KBPopup : public Popup {
protected:
    struct Entry {
        Mod* mod;
        std::string key;
        std::string title;
        Label* value;
    };
    std::vector<Entry> m_entries;
    Label* m_status = nullptr;
    ScrollLayer* m_scroll = nullptr;

    ~KBPopup() {
        g_capture = nullptr;
        if (g_popup == this) g_popup = nullptr;
    }

    void setStatus(std::string const& text) {
        m_status->setText(text);
        fitLabel(m_status, 0.35f, 400.f);
    }

    void startEdit(size_t i) {
        if (i >= m_entries.size()) return;
        setStatus(fmt::format("Press a key on the phone keyboard for: {}  (Backspace = clear)", m_entries[i].title));
        g_capture = [this, i](enumKeyCodes key) { this->applyKey(i, key); };
        if (!g_kbOn) setKeyboard(true);
    }

    void applyKey(size_t i, enumKeyCodes key) {
        if (i >= m_entries.size()) return;
        auto& e = m_entries[i];
        std::vector<Keybind> binds;
        if (key != KEY_Backspace) {
            binds.push_back(Keybind(key, KeyboardModifier::None));
        }
        setBinds(e.mod, e.key, binds);
        this->refresh(i);
        setStatus(binds.empty() ? fmt::format("Cleared: {}", e.title)
                                : fmt::format("Saved: {} = {}", e.title, binds[0].toString()));
    }

    void clearKey(size_t i) {
        if (i >= m_entries.size()) return;
        g_capture = nullptr;
        auto& e = m_entries[i];
        setBinds(e.mod, e.key, {});
        this->refresh(i);
        setStatus(fmt::format("Cleared: {}", e.title));
    }

    void refresh(size_t i) {
        auto& e = m_entries[i];
        e.value->setText(bindText(e.mod, e.key));
        fitLabel(e.value, 0.38f, 105.f);
    }

    bool init() {
        if (!Popup::init(440.f, 270.f)) return false;
        this->setTitle("Keyboard Keybind");

        for (auto mod : Loader::get()->getAllMods()) {
            if (!mod->isLoaded()) continue;
            for (auto const& key : mod->getSettingKeys()) {
                auto setting = cast::typeinfo_pointer_cast<KeybindSettingV3>(mod->getSetting(key));
                if (!setting) continue;
                m_entries.push_back({mod, key, fmt::format("{}: {}", mod->getName(), setting->getDisplayName()), nullptr});
            }
        }

        constexpr float W = 390.f;
        constexpr float H = 185.f;
        constexpr float ROW = 44.f;
        constexpr float OFFY = -10.f;

        auto bg = NineSlice::create("square02b_001.png");
        bg->setColor({0, 0, 0});
        bg->setOpacity(75);
        bg->setContentSize({W, H});
        m_mainLayer->addChildAtPosition(bg, Anchor::Center, ccp(0.f, OFFY));

        m_scroll = ScrollLayer::create(CCSize(W, H));
        m_mainLayer->addChildAtPosition(m_scroll, Anchor::Center, ccp(0.f, OFFY));

        auto content = m_scroll->m_contentLayer;
        float contentH = std::max(H, ROW * static_cast<float>(m_entries.size()));
        content->setContentSize({W, contentH});

        if (m_entries.empty()) {
            auto none = Label::create("No keybinds found", "bigFont.fnt");
            none->setScale(0.45f);
            none->setPosition({W / 2.f, contentH - 30.f});
            content->addChild(none);
        }

        for (size_t i = 0; i < m_entries.size(); i++) {
            auto& e = m_entries[i];
            float y = contentH - ROW / 2.f - ROW * static_cast<float>(i);

            auto modName = Label::create(e.mod->getName(), "bigFont.fnt");
            modName->setColor({160, 170, 190});
            modName->setAnchorPoint({0.f, 0.5f});
            modName->setPosition({8.f, y + 10.f});
            fitLabel(modName, 0.28f, 195.f);
            content->addChild(modName);

            auto setting = cast::typeinfo_pointer_cast<KeybindSettingV3>(e.mod->getSetting(e.key));
            auto title = Label::create(setting ? setting->getDisplayName() : e.key, "bigFont.fnt");
            title->setAnchorPoint({0.f, 0.5f});
            title->setPosition({8.f, y - 7.f});
            fitLabel(title, 0.4f, 195.f);
            content->addChild(title);

            e.value = Label::create(bindText(e.mod, e.key), "bigFont.fnt");
            e.value->setColor({255, 220, 90});
            e.value->setAnchorPoint({0.f, 0.5f});
            e.value->setPosition({212.f, y});
            fitLabel(e.value, 0.38f, 105.f);
            content->addChild(e.value);

            auto editBtn = Button::createWithNode(
                ButtonSprite::create("Edit", "goldFont.fnt", "GJ_button_01.png", 0.6f),
                [this, i](Button*) { this->startEdit(i); }
            );
            editBtn->setPosition({338.f, y});
            content->addChild(editBtn);

            auto clearBtn = Button::createWithNode(
                ButtonSprite::create("X", "goldFont.fnt", "GJ_button_06.png", 0.6f),
                [this, i](Button*) { this->clearKey(i); }
            );
            clearBtn->setPosition({372.f, y});
            content->addChild(clearBtn);
        }
        m_scroll->scrollToTop();

        m_status = Label::create("Tap Edit, then press a key on the phone keyboard", "bigFont.fnt");
        fitLabel(m_status, 0.35f, 400.f);
        m_mainLayer->addChildAtPosition(m_status, Anchor::Bottom, ccp(0.f, 14.f));
        return true;
    }

public:
    static KBPopup* create() {
        auto ret = new KBPopup();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

static void openList() {
    if (g_popup) return;
    if (auto popup = KBPopup::create()) {
        g_popup = popup;
        popup->show();
    }
}

// ---------------------------------------------------------------------------
// floating buttons
// ---------------------------------------------------------------------------
static void applyButtons() {
    if (!g_kbBtn || !g_listBtn) return;
    auto mod = Mod::get();
    bool show = mod->getSettingValue<bool>("show-button") &&
                !(g_inLevel && mod->getSettingValue<bool>("hide-in-level"));
    g_kbBtn->setVisible(show);
    g_listBtn->setVisible(show);

    auto win = CCDirector::sharedDirector()->getWinSize();
    float size = static_cast<float>(mod->getSettingValue<double>("button-size"));
    float x = win.width * static_cast<float>(mod->getSettingValue<double>("button-x")) / 100.f;
    float y = win.height * static_cast<float>(mod->getSettingValue<double>("button-y")) / 100.f;
    x = std::clamp(x, size * 1.8f, std::max(size * 1.8f, win.width - size * 0.6f));
    y = std::clamp(y, size * 0.6f, std::max(size * 0.6f, win.height - size * 0.6f));

    float scale = size / std::max(1.f, g_kbBtn->getContentSize().width);
    g_kbBtn->setScale(scale);
    g_listBtn->setScale(scale);
    g_kbBtn->setPosition({x, y});
    g_listBtn->setPosition({x - size * 1.2f, y});

    auto opacity = static_cast<GLubyte>(
        std::clamp(mod->getSettingValue<double>("button-opacity"), 10.0, 100.0) * 2.55);
    g_kbBtn->setOpacity(g_touchBtn == 1 && g_touchId != -1 ? 255 : opacity);
    g_listBtn->setOpacity(g_touchBtn == 2 && g_touchId != -1 ? 255 : opacity);
    g_kbBtn->setColor(g_kbOn ? ccColor3B{90, 255, 120} : ccColor3B{255, 255, 255});
}

static int buttonAt(CCTouch* touch) {
    for (int id = 1; id <= 2; id++) {
        auto btn = id == 1 ? g_kbBtn : g_listBtn;
        if (!btn || !btn->isVisible() || !btn->getParent()) continue;
        auto local = btn->getParent()->convertToNodeSpace(touch->getLocation());
        float radius = btn->getContentSize().width * btn->getScale() / 2.f + 6.f;
        if (ccpDistance(local, btn->getPosition()) <= radius) return id;
    }
    return 0;
}

$on_game(Loaded) {
    g_kbBtn = CCSprite::create("kbd-button.png"_spr);
    g_listBtn = CCSprite::create("list-button.png"_spr);
    if (!g_kbBtn || !g_listBtn) {
        log::error("failed to load the button images");
        g_kbBtn = nullptr;
        g_listBtn = nullptr;
        return;
    }
    OverlayManager::get()->addChild(g_kbBtn);
    OverlayManager::get()->addChild(g_listBtn);
    g_kbBtn->setZOrder(100);
    g_listBtn->setZOrder(100);
    applyButtons();

    auto mod = Mod::get();
    listenForSettingChanges<bool>("show-button", [](bool) { applyButtons(); }, mod);
    listenForSettingChanges<bool>("hide-in-level", [](bool) { applyButtons(); }, mod);
    listenForSettingChanges<double>("button-x", [](double) { applyButtons(); }, mod);
    listenForSettingChanges<double>("button-y", [](double) { applyButtons(); }, mod);
    listenForSettingChanges<double>("button-size", [](double) { applyButtons(); }, mod);
    listenForSettingChanges<double>("button-opacity", [](double) { applyButtons(); }, mod);

    listenForKeybindSettingPresses("open-list-key", [](Keybind const&, bool down, bool repeat, double) {
        if (down && !repeat) openList();
    });
}

// ---------------------------------------------------------------------------
// hooks
// ---------------------------------------------------------------------------

// Text typed on the phone keyboard (while this mod opened it and no text field
// of the game is being edited) becomes key presses.
class $modify(KKIMEDispatcher, CCIMEDispatcher) {
    void dispatchInsertText(const char* text, int len, enumKeyCodes type) {
        if (g_kbOn && text && !imeHasDelegate()) {
            for (const char* p = text; *p; ++p) {
                handleKey(keyForChar(*p));
            }
            return;
        }
        CCIMEDispatcher::dispatchInsertText(text, len, type);
    }

    void dispatchDeleteBackward() {
        if (g_kbOn && !imeHasDelegate()) {
            handleKey(KEY_Backspace);
            return;
        }
        CCIMEDispatcher::dispatchDeleteBackward();
    }

    // The phone keyboard asks for the current text when it opens; if it is empty
    // it never sends Backspace. Give it some text so Backspace works.
#ifdef GEODE_IS_ANDROID
    const char* getContentText() {
        if (g_kbOn && !imeHasDelegate()) {
            return "                                ";
        }
        return CCIMEDispatcher::getContentText();
    }
#endif // inline on iOS, cannot be hooked there
};

class $modify(KKScheduler, CCScheduler) {
    void update(float dt) {
        CCScheduler::update(dt);

        static int frames = 0;
        if (++frames % 6 != 0 || !g_kbBtn) return;

        bool inLevel = PlayLayer::get() != nullptr || LevelEditorLayer::get() != nullptr;
        bool changed = inLevel != g_inLevel;
        g_inLevel = inLevel;

        // a text field of the game took the keyboard over: our keyboard is gone
        bool hasDelegate = imeHasDelegate();
        if (hasDelegate && !g_hadDelegate && g_kbOn) {
            g_kbOn = false;
            changed = true;
        }
        g_hadDelegate = hasDelegate;

        if (changed) applyButtons();
    }
};

// touches on the floating buttons must not reach the game
class $modify(KKTouchDispatcher, CCTouchDispatcher) {
    void touches(CCSet* set, CCEvent* event, unsigned int type) {
        // type: 0 = began, 1 = moved, 2 = ended, 3 = cancelled
        if (set && g_kbBtn && g_kbBtn->isVisible()) {
            std::vector<CCTouch*> consumed;
            for (CCSetIterator it = set->begin(); it != set->end(); ++it) {
                auto touch = static_cast<CCTouch*>(*it);
                if (!touch) continue;

                if (type == 0) {
                    if (g_touchId == -1) {
                        if (int btn = buttonAt(touch)) {
                            g_touchId = touch->getID();
                            g_touchBtn = btn;
                            consumed.push_back(touch);
                            applyButtons();
                        }
                    }
                } else if (g_touchId != -1 && touch->getID() == g_touchId) {
                    consumed.push_back(touch);
                    if (type >= 2) {
                        int btn = g_touchBtn;
                        bool released = type == 2 && buttonAt(touch) == btn;
                        g_touchId = -1;
                        g_touchBtn = 0;
                        applyButtons();
                        if (released) {
                            if (btn == 1) setKeyboard(!g_kbOn);
                            else openList();
                        }
                    }
                }
            }
            for (auto touch : consumed) {
                set->removeObject(touch);
            }
            if (!consumed.empty() && set->count() == 0) {
                return;
            }
        }
        CCTouchDispatcher::touches(set, event, type);
    }
};
