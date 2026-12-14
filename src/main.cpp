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
#include <limits>
#include <cstdlib>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <vector>

using namespace geode::prelude;

// ---------------------------------------------------------------------------
// state
// ---------------------------------------------------------------------------
static bool g_kbOn = false;                           // the phone keyboard is opened by this mod
static std::function<void(enumKeyCodes)> g_capture;   // set while the list waits for a key
static CCSprite* g_listBtn = nullptr;
static bool g_inLevel = false;
static bool g_paused = false; // pause menu open: buttons are shown again

static bool hiddenByLevel() {
    return g_inLevel && !g_paused && Mod::get()->getSettingValue<bool>("hide-in-level");
}
static bool g_hadDelegate = false;
static int g_touchId = -1;
static int g_touchBtn = 0; // 1 = keyboard button, 2 = list button

class KBPopup;
static WeakRef<Popup> g_popupRef; // (KBPopup is not complete yet here)

static std::function<void()> g_kbChanged; // the open list refreshes its keyboard button

static void applyButtons();
static void openList();

// ---------------------------------------------------------------------------
// keys
// ---------------------------------------------------------------------------
static double nowSeconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

static void postKey(enumKeyCodes key, KeyboardInputData::Action action, KeyboardModifier mods = KeyboardModifier::None) {
    double ts = nowSeconds();
    KeyboardInputData data(key, action, KeyboardInputData::Native{0, 0}, ts, mods);
    // same as Geode does for a real keyboard: first the keybind settings of the
    // mods (the event needs the key as its filter), then the game itself
    if (KeyboardInputEvent(key).send(data) != ListenerResult::Propagate) return;
    if (auto dispatcher = CCDirector::sharedDirector()->getKeyboardDispatcher()) {
        dispatcher->dispatchKeyboardMSG(key, action != KeyboardInputData::Action::Release, false, ts);
    }
}

// The phone keyboard has no "key up", so a key is a short press + release.
static void tapKey(enumKeyCodes key, KeyboardModifier mods = KeyboardModifier::None) {
    postKey(key, KeyboardInputData::Action::Press, mods);
    std::thread([key, mods] {
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        queueInMainThread([key, mods] {
            postKey(key, KeyboardInputData::Action::Release, mods);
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

static void setKeyboard(bool on);

// name of a key for a custom overlay (a letter, a number or a sign)
static std::string keyLabel(enumKeyCodes key) {
    if (key == KEY_Space) return "Space";
    if (key == KEY_Tab) return "Tab";
    for (char c : std::string("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789,.-=;'/[]\\`")) {
        if (keyForChar(c) == key) return std::string(1, c);
    }
    return "Key";
}

static void handleKey(enumKeyCodes key) {
    if (key == KEY_None) return;
    // Enter (the check mark of the phone keyboard) closes the keyboard
    if (key == KEY_Enter) {
        bool capturing = static_cast<bool>(g_capture);
        g_capture = nullptr;
        if (!capturing) tapKey(key);
        setKeyboard(false);
        return;
    }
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
    if (g_kbChanged) g_kbChanged();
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

static void resetBinds(Mod* mod, std::string const& key) {
    if (auto setting = cast::typeinfo_pointer_cast<KeybindSettingV3>(mod->getSetting(key))) {
        setting->setValue(std::vector<Keybind>(setting->getDefaultValue()));
    }
}

static void fitLabel(Label* label, float baseScale, float maxWidth) {
    label->setScale(baseScale);
    float w = label->getContentSize().width * baseScale;
    if (w > maxWidth && w > 0.f) {
        label->setScale(baseScale * maxWidth / w);
    }
}

// ---------------------------------------------------------------------------
// keybind overlays: an on-screen button for a keybind (shows the key, taps it)
// ---------------------------------------------------------------------------
struct OverlayDef {
    std::string modID;
    std::string key;
    float x = 0.f;
    float y = 0.f;
};

struct OverlayNode {
    OverlayDef def;
    CCNode* node = nullptr;
    NineSlice* border = nullptr;
    NineSlice* inner = nullptr;
    Label* label = nullptr;
    std::string text;
};

static constexpr float OV_SIZE = 40.f;
static std::vector<OverlayNode> g_ovs;
static bool g_ovLoaded = false;
static bool g_ovHidden = false; // all overlays hidden at once
static int g_ovTouchId = -1;
static int g_ovIndex = -1;
static bool g_ovDragging = false;
static bool g_ovCancelled = false; // swiped while dragging is off: neither tap nor move
static bool g_ovDragOn = true;     // overlays can be dragged
static CCPoint g_ovDragStart;
static CCPoint g_ovPosStart;

// colors of the icon of this mod
static constexpr ccColor3B OV_BORDER = {120, 200, 255};
static constexpr ccColor3B OV_BG = {24, 28, 44};
static constexpr ccColor3B OV_TEXT = {235, 238, 245};

// "custom key" overlays (modID "@key"): they press any key, also for mods that
// have no Geode keybind setting (QOLMod...). The key is stored as a number.
static constexpr char const* CUSTOM_ID = "@key";

static std::string overlayText(OverlayDef const& def) {
    if (def.modID == CUSTOM_ID) return keyLabel(static_cast<enumKeyCodes>(std::atoi(def.key.c_str())));
    auto mod = Loader::get()->getLoadedMod(def.modID);
    if (!mod) return "?";
    auto binds = mod->getSettingValue<std::vector<Keybind>>(def.key);
    return binds.empty() ? "None" : binds[0].toString();
}

static void saveOverlays() {
    std::string out;
    for (auto const& o : g_ovs) {
        out += o.def.modID + "\t" + o.def.key + "\t" + std::to_string(o.def.x) + "\t" +
               std::to_string(o.def.y) + "\n";
    }
    Mod::get()->setSavedValue<std::string>("overlays", out);
    (void)Mod::get()->saveData(); // keep the position even if the game is killed
}

static void setOverlayText(OverlayNode& o, std::string const& text) {
    o.text = text;
    o.label->setText(text);
    fitLabel(o.label, 0.55f, OV_SIZE - 10.f);
}

static void createOverlay(OverlayDef const& def) {
    OverlayNode o;
    o.def = def;
    o.node = CCNode::create();
    o.node->setContentSize({OV_SIZE, OV_SIZE});
    o.node->setAnchorPoint({0.5f, 0.5f});
    CCPoint center = {OV_SIZE / 2.f, OV_SIZE / 2.f};

    o.border = NineSlice::create("square02b_001.png");
    o.border->setAnchorPoint({0.5f, 0.5f});
    o.border->setContentSize({OV_SIZE, OV_SIZE});
    o.border->setColor(OV_BORDER);
    o.border->setPosition(center);
    o.node->addChild(o.border);

    o.inner = NineSlice::create("square02b_001.png");
    o.inner->setAnchorPoint({0.5f, 0.5f});
    o.inner->setContentSize({OV_SIZE - 5.f, OV_SIZE - 5.f});
    o.inner->setColor(OV_BG);
    o.inner->setPosition(center);
    o.node->addChild(o.inner);

    o.label = Label::create("", "bigFont.fnt");
    o.label->setColor(OV_TEXT);
    o.label->setPosition(center);
    o.node->addChild(o.label);
    setOverlayText(o, overlayText(def));

    OverlayManager::get()->addChild(o.node);
    o.node->setZOrder(99);
    g_ovs.push_back(o);
}

static void refreshOverlays() {
    auto mod = Mod::get();
    bool show = mod->getSettingValue<bool>("show-button") &&
                !hiddenByLevel() && !g_ovHidden;
    auto win = CCDirector::sharedDirector()->getWinSize();
    float size = static_cast<float>(mod->getSettingValue<double>("button-size"));
    float scale = size / OV_SIZE;
    auto opacity = static_cast<GLubyte>(
        std::clamp(mod->getSettingValue<double>("button-opacity"), 10.0, 100.0) * 2.55);
    for (size_t i = 0; i < g_ovs.size(); i++) {
        auto& o = g_ovs[i];
        o.def.x = std::clamp(o.def.x, size * 0.5f, std::max(size * 0.5f, win.width - size * 0.5f));
        o.def.y = std::clamp(o.def.y, size * 0.5f, std::max(size * 0.5f, win.height - size * 0.5f));
        o.node->setVisible(show);
        o.node->setScale(scale);
        o.node->setPosition({o.def.x, o.def.y});
        GLubyte op = (g_ovTouchId != -1 && g_ovIndex == static_cast<int>(i)) ? 255 : opacity;
        o.border->setOpacity(op);
        o.inner->setOpacity(op);
        auto text = overlayText(o.def);
        if (text != o.text) setOverlayText(o, text);
    }
}

static void loadOverlays() {
    if (g_ovLoaded) return;
    g_ovLoaded = true;
    g_ovHidden = Mod::get()->getSavedValue<bool>("overlays-hidden", false);
    g_ovDragOn = Mod::get()->getSavedValue<bool>("overlays-drag", true);
    auto data = Mod::get()->getSavedValue<std::string>("overlays");
    size_t pos = 0;
    while (pos < data.size()) {
        size_t end = data.find('\n', pos);
        if (end == std::string::npos) end = data.size();
        std::string line = data.substr(pos, end - pos);
        pos = end + 1;

        std::vector<std::string> parts;
        size_t p = 0;
        while (true) {
            size_t t = line.find('\t', p);
            if (t == std::string::npos) {
                parts.push_back(line.substr(p));
                break;
            }
            parts.push_back(line.substr(p, t - p));
            p = t + 1;
        }
        if (parts.size() != 4 || parts[0].empty() || parts[1].empty()) continue;
        OverlayDef def;
        def.modID = parts[0];
        def.key = parts[1];
        def.x = std::strtof(parts[2].c_str(), nullptr);
        def.y = std::strtof(parts[3].c_str(), nullptr);
        createOverlay(def);
    }
    refreshOverlays();
}

static int overlayIndex(std::string const& modID, std::string const& key) {
    for (size_t i = 0; i < g_ovs.size(); i++) {
        if (g_ovs[i].def.modID == modID && g_ovs[i].def.key == key) return static_cast<int>(i);
    }
    return -1;
}

static void addOverlay(std::string const& modID, std::string const& key) {
    if (overlayIndex(modID, key) >= 0) return;
    auto win = CCDirector::sharedDirector()->getWinSize();
    OverlayDef def;
    def.modID = modID;
    def.key = key;
    float n = static_cast<float>(g_ovs.size() % 6);
    def.x = win.width * 0.5f + (n - 2.5f) * 50.f;
    def.y = win.height * 0.62f;
    createOverlay(def);
    saveOverlays();
    refreshOverlays();
}

static void removeOverlay(int index) {
    if (index < 0 || index >= static_cast<int>(g_ovs.size())) return;
    g_ovs[index].node->removeFromParent();
    g_ovs.erase(g_ovs.begin() + index);
    saveOverlays();
}

static int overlayAt(CCTouch* touch) {
    for (int i = static_cast<int>(g_ovs.size()) - 1; i >= 0; i--) {
        auto& o = g_ovs[i];
        if (!o.node->isVisible() || !o.node->getParent()) continue;
        auto local = o.node->getParent()->convertToNodeSpace(touch->getLocation());
        float radius = OV_SIZE * o.node->getScale() / 2.f + 4.f;
        if (ccpDistance(local, o.node->getPosition()) <= radius) return i;
    }
    return -1;
}

// ---------------------------------------------------------------------------
// overlay modes: what an overlay does while the finger stays on it
//   0 = tap (a short press), 1 = hold (the key stays down), 2 = spam (the key is
//   pressed again and again). Saved per keybind, also for "+ Key" overlays.
// ---------------------------------------------------------------------------
static std::map<std::string, int> g_modes;
static bool g_modesLoaded = false;

static std::string modeID(std::string const& modID, std::string const& key) {
    return modID + "\t" + key;
}

static void saveModes() {
    std::string out;
    for (auto const& [id, mode] : g_modes) {
        if (mode != 0) out += id + "\t" + std::to_string(mode) + "\n";
    }
    Mod::get()->setSavedValue<std::string>("overlay-modes", out);
    (void)Mod::get()->saveData();
}

static void loadModes() {
    if (g_modesLoaded) return;
    g_modesLoaded = true;
    auto data = Mod::get()->getSavedValue<std::string>("overlay-modes");
    size_t pos = 0;
    while (pos < data.size()) {
        size_t end = data.find('\n', pos);
        if (end == std::string::npos) end = data.size();
        std::string line = data.substr(pos, end - pos);
        pos = end + 1;

        // modID \t key \t mode
        size_t last = line.rfind('\t');
        if (last == std::string::npos || last == 0) continue;
        int mode = std::atoi(line.c_str() + last + 1);
        if (mode < 1 || mode > 2) continue;
        g_modes[line.substr(0, last)] = mode;
    }
}

static int overlayMode(std::string const& modID, std::string const& key) {
    loadModes();
    auto it = g_modes.find(modeID(modID, key));
    return it == g_modes.end() ? 0 : it->second;
}

static void setOverlayMode(std::string const& modID, std::string const& key, int mode) {
    loadModes();
    if (mode == 0) g_modes.erase(modeID(modID, key));
    else g_modes[modeID(modID, key)] = mode;
    saveModes();
}

// the key (and modifiers) an overlay presses; false if it has none
static bool overlayKey(int index, enumKeyCodes& key, KeyboardModifier& mods) {
    if (index < 0 || index >= static_cast<int>(g_ovs.size())) return false;
    auto const& def = g_ovs[index].def;
    if (def.modID == CUSTOM_ID) {
        key = static_cast<enumKeyCodes>(std::atoi(def.key.c_str()));
        mods = KeyboardModifier::None;
        return key != KEY_None;
    }
    auto mod = Loader::get()->getLoadedMod(def.modID);
    if (!mod) return false;
    auto binds = mod->getSettingValue<std::vector<Keybind>>(def.key);
    if (binds.empty()) return false;
    key = binds[0].key;
    mods = binds[0].modifiers;
    return true;
}

static void pressOverlay(int index) {
    enumKeyCodes key = KEY_None;
    KeyboardModifier mods = KeyboardModifier::None;
    if (overlayKey(index, key, mods)) tapKey(key, mods);
}

// hold mode: real key down while the finger is on the overlay, key up when it lifts
static bool g_holdOn = false;
static enumKeyCodes g_holdKey = KEY_None;
static KeyboardModifier g_holdMods = KeyboardModifier::None;

// spam mode: press + release over and over while the finger is on the overlay
static bool g_spamOn = false;
static bool g_spamDown = false;
static float g_spamTimer = 0.f;
static enumKeyCodes g_spamKey = KEY_None;
static KeyboardModifier g_spamMods = KeyboardModifier::None;

static float spamHalfPeriod() {
    double rate = std::clamp(Mod::get()->getSettingValue<double>("spam-rate"), 2.0, 30.0);
    return static_cast<float>(0.5 / rate); // time the key stays down / up
}

static void startHold(int index) {
    enumKeyCodes key = KEY_None;
    KeyboardModifier mods = KeyboardModifier::None;
    if (!overlayKey(index, key, mods)) return;
    g_holdOn = true;
    g_holdKey = key;
    g_holdMods = mods;
    postKey(key, KeyboardInputData::Action::Press, mods);
}

static void startSpam(int index) {
    enumKeyCodes key = KEY_None;
    KeyboardModifier mods = KeyboardModifier::None;
    if (!overlayKey(index, key, mods)) return;
    g_spamOn = true;
    g_spamKey = key;
    g_spamMods = mods;
    g_spamTimer = 0.f;
    g_spamDown = true;
    postKey(key, KeyboardInputData::Action::Press, mods);
}

static void stopOverlayKeys() {
    if (g_holdOn) {
        g_holdOn = false;
        postKey(g_holdKey, KeyboardInputData::Action::Release, g_holdMods);
    }
    if (g_spamOn) {
        g_spamOn = false;
        if (g_spamDown) {
            g_spamDown = false;
            postKey(g_spamKey, KeyboardInputData::Action::Release, g_spamMods);
        }
    }
}

class KBPopup : public Popup {
protected:
    struct Entry {
        Mod* mod;
        std::string key;
        std::string modName;
        std::string title;
        Label* value;
    };
    std::vector<Entry> m_entries;
    std::string m_tab; // empty = all mods
    Label* m_status = nullptr;
    ScrollLayer* m_scroll = nullptr;
    CCNode* m_tabNode = nullptr;
    CCNode* m_kbNode = nullptr;
    CCNode* m_ovNode = nullptr;
    CCNode* m_dragNode = nullptr;
    size_t m_page = 0;

    static constexpr float W = 390.f;
    static constexpr float H = 178.f;
    static constexpr float ROW = 44.f;

    ~KBPopup() {
        g_capture = nullptr;
        g_kbChanged = nullptr;
    }

    void setStatus(std::string const& text) {
        m_status->setText(text);
        fitLabel(m_status, 0.32f, 175.f);
    }

    void startEdit(size_t i) {
        if (i >= m_entries.size()) return;
        setStatus(fmt::format("Press a key: {}", m_entries[i].title));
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

    void toggleOverlay(size_t i) {
        if (i >= m_entries.size()) return;
        g_capture = nullptr;
        auto& e = m_entries[i];
        std::string id = std::string(e.mod->getID());
        int idx = overlayIndex(id, e.key);
        if (idx >= 0) {
            removeOverlay(idx);
            setStatus(fmt::format("Overlay removed: {}", e.title));
        } else {
            addOverlay(id, e.key);
            setStatus("Overlay added: drag it anywhere");
        }
        // the button changes (Overlay / Remove): rebuild the rows, same scroll place
        queueInMainThread([self = Ref<Popup>(this)] {
            auto popup = static_cast<KBPopup*>(self.data());
            float y = popup->m_scroll->m_contentLayer->getPositionY();
            popup->buildRows();
            popup->m_scroll->m_contentLayer->setPositionY(y);
        });
    }

    // rebuild the rows and stay at the same scroll place
    void rebuildKeepScroll() {
        queueInMainThread([self = Ref<Popup>(this)] {
            auto popup = static_cast<KBPopup*>(self.data());
            float y = popup->m_scroll->m_contentLayer->getPositionY();
            popup->buildRows();
            popup->m_scroll->m_contentLayer->setPositionY(y);
        });
    }

    // Hold / Spam: pressing the active one again goes back to a normal tap
    void toggleMode(std::string const& modID, std::string const& key, int target) {
        g_capture = nullptr;
        int next = overlayMode(modID, key) == target ? 0 : target;
        setOverlayMode(modID, key, next);
        this->rebuildKeepScroll();
    }

    // the two buttons of a row: Hold (key stays down while the overlay is held)
    // and Spam (key is pressed again and again while the overlay is held)
    void addModeButtons(CCNode* content, float y, std::string const& modID, std::string const& key) {
        int mode = overlayMode(modID, key);
        auto make = [&](char const* text, int target, float x) {
            bool on = mode == target;
            auto btn = Button::createWithNode(
                ButtonSprite::create(text, "goldFont.fnt", on ? "GJ_button_01.png" : "GJ_button_04.png", 0.32f),
                [this, modID, key, target](Button*) { this->toggleMode(modID, key, target); }
            );
            btn->setScaleMultiplier(1.04f);
            btn->setPosition({x, y});
            content->addChild(btn);
        };
        make("Hold", 1, 117.f);
        make("Spam", 2, 150.f);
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
        if (!e.value) return;
        e.value->setText(bindText(e.mod, e.key));
        fitLabel(e.value, 0.38f, 68.f);
    }

    bool inTab(Entry const& e) const {
        return m_tab.empty() || e.modName == m_tab;
    }

    void resetScope() {
        g_capture = nullptr;
        size_t n = 0;
        for (size_t i = 0; i < m_entries.size(); i++) {
            if (!inTab(m_entries[i])) continue;
            resetBinds(m_entries[i].mod, m_entries[i].key);
            this->refresh(i);
            n++;
        }
        setStatus(fmt::format("Reset {} keybind(s) to default", n));
    }

    void askReset() {
        std::string what = m_tab.empty() ? "ALL keybinds of ALL mods" : fmt::format("all keybinds of {}", m_tab);
        createQuickPopup(
            "Reset keybinds",
            fmt::format("Reset {} to their default?", what),
            "Cancel", "Reset",
            [self = Ref<Popup>(this)](FLAlertLayer*, bool btn2) {
                if (btn2) static_cast<KBPopup*>(self.data())->resetScope();
            }
        );
    }

    void selectTab(std::string tab) {
        g_capture = nullptr;
        m_tab = std::move(tab);
        // the tab button that was tapped is rebuilt, so do it a moment later
        queueInMainThread([self = Ref<Popup>(this)] {
            auto popup = static_cast<KBPopup*>(self.data());
            popup->buildTabs();
            popup->buildRows();
        });
    }

    void tabStep(int d) {
        g_capture = nullptr;
        if (d < 0 && m_page > 0) m_page--;
        else if (d > 0) m_page++;
        queueInMainThread([self = Ref<Popup>(this)] { static_cast<KBPopup*>(self.data())->buildTabs(); });
    }

    // One tab: a bar of the wanted width with the mod name in it.
    Button* makeTab(std::string const& name, float width, bool selected) {
        constexpr float TH = 26.f;
        auto bar = NineSlice::create("square02b_001.png");
        bar->setContentSize({width, TH});
        bar->setColor(selected ? ccColor3B{60, 200, 70} : ccColor3B{70, 72, 84});
        auto label = Label::create(name, "goldFont.fnt");
        fitLabel(label, 0.45f, width - 12.f);
        label->setPosition({width / 2.f, TH / 2.f});
        bar->addChild(label);
        auto btn = Button::createWithNode(bar, [this, name](Button*) {
            this->selectTab(name == "All" ? std::string() : name);
        });
        btn->setScaleMultiplier(1.03f);
        return btn;
    }

    // The tabs are shown a page at a time (as many as fit, stretched to fill the
    // whole row); the arrows at both ends go to the previous / next page.
    void buildTabs() {
        m_tabNode->removeAllChildren();

        std::vector<std::string> names;
        for (auto const& e : m_entries) {
            if (std::find(names.begin(), names.end(), e.modName) == names.end()) names.push_back(e.modName);
        }
        std::sort(names.begin(), names.end());
        names.insert(names.begin(), "All");

        constexpr float GAP = 8.f;
        constexpr float ARROW = 30.f;
        constexpr float MAXTAB = 130.f;
        float rowW = W - 2.f * (ARROW + GAP); // room between the two arrows

        // natural width of every tab
        std::vector<float> natural;
        for (auto const& n : names) {
            auto probe = Label::create(n, "goldFont.fnt");
            natural.push_back(std::clamp(probe->getContentSize().width * 0.45f + 18.f, 44.f, MAXTAB));
        }
        // split into pages
        std::vector<std::pair<size_t, size_t>> pages; // [first, end)
        for (size_t k = 0; k < names.size();) {
            size_t first = k;
            float used = 0.f;
            while (k < names.size()) {
                float need = used + natural[k] + (k > first ? GAP : 0.f);
                if (need > rowW && k > first) break;
                used = need;
                k++;
            }
            pages.push_back({first, k});
        }
        if (m_page >= pages.size()) m_page = pages.size() - 1;
        auto [first, end] = pages[m_page];

        // stretch the tabs of this page over the whole row
        float sum = 0.f;
        for (size_t k = first; k < end; k++) sum += natural[k];
        size_t n = end - first;
        float extra = (rowW - sum - GAP * static_cast<float>(n - 1)) / static_cast<float>(n);
        float x = -rowW / 2.f;
        for (size_t k = first; k < end; k++) {
            float w = std::min(natural[k] + std::max(0.f, extra), rowW);
            bool selected = names[k] == "All" ? m_tab.empty() : names[k] == m_tab;
            auto btn = makeTab(names[k], w, selected);
            btn->setPosition({x + w / 2.f, 0.f});
            m_tabNode->addChild(btn);
            x += w + GAP;
        }

        if (m_page > 0) {
            auto l = Button::createWithNode(
                ButtonSprite::create("<", "goldFont.fnt", "GJ_button_06.png", 0.5f),
                [this](Button*) { this->tabStep(-1); });
            l->setScaleMultiplier(1.04f);
            l->setPosition({-W / 2.f + ARROW / 2.f, 0.f});
            m_tabNode->addChild(l);
        }
        if (m_page + 1 < pages.size()) {
            auto r = Button::createWithNode(
                ButtonSprite::create(">", "goldFont.fnt", "GJ_button_06.png", 0.5f),
                [this](Button*) { this->tabStep(1); });
            r->setScaleMultiplier(1.04f);
            r->setPosition({W / 2.f - ARROW / 2.f, 0.f});
            m_tabNode->addChild(r);
        }
    }

    // button that turns the phone keyboard on/off (green = on)
    void buildKbButton() {
        if (m_kbNode) m_kbNode->removeFromParent();
        auto spr = ButtonSprite::create(g_kbOn ? "Keyboard: ON" : "Keyboard: OFF", "goldFont.fnt",
                                        g_kbOn ? "GJ_button_01.png" : "GJ_button_06.png", 0.5f);
        auto btn = Button::createWithNode(spr, [this](Button*) {
            g_capture = nullptr;
            setKeyboard(!g_kbOn);
            queueInMainThread([self = Ref<Popup>(this)] { static_cast<KBPopup*>(self.data())->buildKbButton(); });
        });
        btn->setScaleMultiplier(1.04f);
        m_kbNode = btn;
        m_mainLayer->addChildAtPosition(btn, Anchor::Bottom, ccp(-168.f, 24.f));
    }

    // button that hides/shows every overlay at once
    void buildOvButton() {
        if (m_ovNode) m_ovNode->removeFromParent();
        auto spr = ButtonSprite::create(g_ovHidden ? "Overlays: OFF" : "Overlays: ON", "goldFont.fnt",
                                        g_ovHidden ? "GJ_button_06.png" : "GJ_button_01.png", 0.5f);
        auto btn = Button::createWithNode(spr, [this](Button*) {
            g_ovHidden = !g_ovHidden;
            Mod::get()->setSavedValue<bool>("overlays-hidden", g_ovHidden);
            (void)Mod::get()->saveData();
            refreshOverlays();
            queueInMainThread([self = Ref<Popup>(this)] { static_cast<KBPopup*>(self.data())->buildOvButton(); });
        });
        btn->setScaleMultiplier(1.04f);
        m_ovNode = btn;
        m_mainLayer->addChildAtPosition(btn, Anchor::Bottom, ccp(-52.f, 24.f));
    }

    // button that allows/forbids dragging the overlays
    void buildDragButton() {
        if (m_dragNode) m_dragNode->removeFromParent();
        auto spr = ButtonSprite::create(g_ovDragOn ? "Drag: ON" : "Drag: OFF", "goldFont.fnt",
                                        g_ovDragOn ? "GJ_button_01.png" : "GJ_button_06.png", 0.5f);
        auto btn = Button::createWithNode(spr, [this](Button*) {
            g_ovDragOn = !g_ovDragOn;
            Mod::get()->setSavedValue<bool>("overlays-drag", g_ovDragOn);
            (void)Mod::get()->saveData();
            queueInMainThread([self = Ref<Popup>(this)] { static_cast<KBPopup*>(self.data())->buildDragButton(); });
        });
        btn->setScaleMultiplier(1.04f);
        m_dragNode = btn;
        m_mainLayer->addChildAtPosition(btn, Anchor::Bottom, ccp(56.f, 24.f));
    }

    // "+ Key": the next key of the phone keyboard becomes an overlay button that
    // presses that key (press the same key again to remove it)
    void buildCustomKeyButton() {
        auto btn = Button::createWithNode(
            ButtonSprite::create("+ Key", "goldFont.fnt", "GJ_button_02.png", 0.5f),
            [this](Button*) {
                Notification::create("Press a key on the keyboard (again = remove)",
                                     NotificationIcon::None, 2.5f)->show();
                g_capture = [](enumKeyCodes key) {
                    if (key == KEY_None || key == KEY_Backspace) return;
                    std::string id = std::to_string(static_cast<int>(key));
                    int idx = overlayIndex(CUSTOM_ID, id);
                    if (idx >= 0) {
                        removeOverlay(idx);
                        Notification::create("Key overlay removed: " + keyLabel(key),
                                             NotificationIcon::None, 1.5f)->show();
                    } else {
                        addOverlay(CUSTOM_ID, id);
                        Notification::create("Key overlay added: " + keyLabel(key),
                                             NotificationIcon::None, 1.5f)->show();
                    }
                };
                if (!g_kbOn) setKeyboard(true);
            }
        );
        btn->setScaleMultiplier(1.04f);
        m_mainLayer->addChildAtPosition(btn, Anchor::Top, ccp(-168.f, -17.f));
    }

    void buildRows() {
        for (auto& e : m_entries) e.value = nullptr;
        auto content = m_scroll->m_contentLayer;
        content->removeAllChildren();

        std::vector<size_t> shown;
        for (size_t i = 0; i < m_entries.size(); i++) {
            if (inTab(m_entries[i])) shown.push_back(i);
        }
        // "+ Key" overlays have no keybind setting, so they get their own rows (All tab)
        std::vector<std::string> customKeys;
        if (m_tab.empty()) {
            for (auto const& o : g_ovs) {
                if (o.def.modID == CUSTOM_ID) customKeys.push_back(o.def.key);
            }
        }

        float contentH = std::max(H, ROW * static_cast<float>(shown.size() + customKeys.size()));
        content->setContentSize({W, contentH});

        if (shown.empty() && customKeys.empty()) {
            auto none = Label::create("No keybinds found", "bigFont.fnt");
            none->setScale(0.45f);
            none->setPosition({W / 2.f, contentH - 30.f});
            content->addChild(none);
        }

        for (size_t row = 0; row < shown.size(); row++) {
            size_t i = shown[row];
            auto& e = m_entries[i];
            float y = contentH - ROW / 2.f - ROW * static_cast<float>(row);

            auto modName = Label::create(e.modName, "bigFont.fnt");
            modName->setColor({160, 170, 190});
            modName->setAnchorPoint({0.f, 0.5f});
            modName->setPosition({8.f, y + 10.f});
            fitLabel(modName, 0.28f, 98.f);
            content->addChild(modName);

            auto title = Label::create(e.title, "bigFont.fnt");
            title->setAnchorPoint({0.f, 0.5f});
            title->setPosition({8.f, y - 7.f});
            fitLabel(title, 0.4f, 98.f);
            content->addChild(title);

            e.value = Label::create(bindText(e.mod, e.key), "bigFont.fnt");
            e.value->setColor({255, 220, 90});
            e.value->setAnchorPoint({0.f, 0.5f});
            e.value->setPosition({168.f, y});
            fitLabel(e.value, 0.38f, 62.f);
            content->addChild(e.value);

            auto editBtn = Button::createWithNode(
                ButtonSprite::create("Edit", "goldFont.fnt", "GJ_button_01.png", 0.6f),
                [this, i](Button*) { this->startEdit(i); }
            );
            bool hasOverlay = overlayIndex(std::string(e.mod->getID()), e.key) >= 0;
            auto overlayBtn = Button::createWithNode(
                ButtonSprite::create(hasOverlay ? "Remove" : "Overlay", "goldFont.fnt",
                                     hasOverlay ? "GJ_button_04.png" : "GJ_button_02.png", 0.45f),
                [this, i](Button*) { this->toggleOverlay(i); }
            );
            overlayBtn->setScaleMultiplier(1.04f);
            overlayBtn->setPosition({260.f, y});
            content->addChild(overlayBtn);

            this->addModeButtons(content, y, std::string(e.mod->getID()), e.key);

            editBtn->setPosition({328.f, y});
            content->addChild(editBtn);

            auto clearBtn = Button::createWithNode(
                ButtonSprite::create("X", "goldFont.fnt", "GJ_button_06.png", 0.6f),
                [this, i](Button*) { this->clearKey(i); }
            );
            clearBtn->setPosition({369.f, y});
            content->addChild(clearBtn);
        }

        for (size_t k = 0; k < customKeys.size(); k++) {
            std::string keyID = customKeys[k];
            std::string keyName = keyLabel(static_cast<enumKeyCodes>(std::atoi(keyID.c_str())));
            float y = contentH - ROW / 2.f - ROW * static_cast<float>(shown.size() + k);

            auto modName = Label::create("Custom key", "bigFont.fnt");
            modName->setColor({160, 170, 190});
            modName->setAnchorPoint({0.f, 0.5f});
            modName->setPosition({8.f, y + 10.f});
            fitLabel(modName, 0.28f, 98.f);
            content->addChild(modName);

            auto title = Label::create("Key " + keyName, "bigFont.fnt");
            title->setAnchorPoint({0.f, 0.5f});
            title->setPosition({8.f, y - 7.f});
            fitLabel(title, 0.4f, 98.f);
            content->addChild(title);

            auto value = Label::create(keyName, "bigFont.fnt");
            value->setColor({255, 220, 90});
            value->setAnchorPoint({0.f, 0.5f});
            value->setPosition({168.f, y});
            fitLabel(value, 0.38f, 62.f);
            content->addChild(value);

            this->addModeButtons(content, y, CUSTOM_ID, keyID);

            auto removeBtn = Button::createWithNode(
                ButtonSprite::create("Remove", "goldFont.fnt", "GJ_button_04.png", 0.45f),
                [this, keyID](Button*) {
                    g_capture = nullptr;
                    removeOverlay(overlayIndex(CUSTOM_ID, keyID));
                    this->rebuildKeepScroll();
                }
            );
            removeBtn->setScaleMultiplier(1.04f);
            removeBtn->setPosition({260.f, y});
            content->addChild(removeBtn);
        }
        m_scroll->scrollToTop();

    }

    bool init() {
        if (!Popup::init(440.f, 290.f)) return false;
        this->setTitle("Keyboard Keybind");

        for (auto mod : Loader::get()->getAllMods()) {
            if (!mod->isLoaded()) continue;
            for (auto const& key : mod->getSettingKeys()) {
                auto setting = cast::typeinfo_pointer_cast<KeybindSettingV3>(mod->getSetting(key));
                if (!setting) continue;
                m_entries.push_back({mod, key, std::string(mod->getName()), setting->getDisplayName(), nullptr});
            }
        }

        // tabs: All + one per mod
        m_tabNode = CCNode::create();
        // zero size: the children are placed around the center of this node
        m_tabNode->setContentSize({0.f, 0.f});
        m_mainLayer->addChildAtPosition(m_tabNode, Anchor::Center, ccp(0.f, 99.f));

        // list
        auto bg = NineSlice::create("square02b_001.png");
        bg->setColor({0, 0, 0});
        bg->setOpacity(75);
        bg->setContentSize({W, H});
        m_mainLayer->addChildAtPosition(bg, Anchor::Center, ccp(0.f, -10.f));
        m_scroll = ScrollLayer::create(CCSize(W, H));
        m_mainLayer->addChildAtPosition(m_scroll, Anchor::Center, ccp(0.f, -10.f));

        // bottom row: keyboard button, hint, reset
        m_status = Label::create("", "bigFont.fnt");
        m_status->setVisible(false); // hints are not shown any more; the place is used by the Drag button
        m_mainLayer->addChild(m_status);

        auto resetBtn = Button::createWithNode(
            ButtonSprite::create("Reset All", "goldFont.fnt", "GJ_button_06.png", 0.5f),
            [this](Button*) { this->askReset(); });
        resetBtn->setScaleMultiplier(1.04f);
        m_mainLayer->addChildAtPosition(resetBtn, Anchor::Bottom, ccp(168.f, 24.f));
        this->buildKbButton();
        this->buildOvButton();
        this->buildDragButton();
        this->buildCustomKeyButton();
        g_kbChanged = [self = WeakRef<Popup>(this)] {
            queueInMainThread([self] {
                if (auto popup = self.lock()) static_cast<KBPopup*>(popup.data())->buildKbButton();
            });
        };

        this->buildTabs();
        this->buildRows();
        return true;
    }

public:
    void closeList() {
        this->onClose(nullptr);
    }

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
    if (auto open = g_popupRef.lock()) {
        if (open->getParent()) {
            // tapping the button again closes the list
            static_cast<KBPopup*>(open.data())->closeList();
            return;
        }
    }
    if (auto popup = KBPopup::create()) {
        g_popupRef = WeakRef<Popup>(popup);
        popup->show();
    }
}

// ---------------------------------------------------------------------------
// floating buttons
//  - main button (list icon): can be dragged anywhere, tap = keybind list
//  - keyboard button: fixed at the top right, tap = phone keyboard on/off
// ---------------------------------------------------------------------------
static CCPoint g_mainPos;
static bool g_hasMainPos = false;
static bool g_dragging = false;
static CCPoint g_dragStart;
static CCPoint g_posStart;

static void applyButtons() {
    if (!g_listBtn) return;
    auto mod = Mod::get();
    bool show = mod->getSettingValue<bool>("show-button") &&
                !hiddenByLevel();
    g_listBtn->setVisible(show);

    auto win = CCDirector::sharedDirector()->getWinSize();
    float size = static_cast<float>(mod->getSettingValue<double>("button-size"));
    g_listBtn->setScale(size / std::max(1.f, g_listBtn->getContentSize().width));

    if (!g_hasMainPos) {
        g_hasMainPos = true;
        if (mod->hasSavedValue("btn-x") && mod->hasSavedValue("btn-y")) {
            g_mainPos = ccp(static_cast<float>(mod->getSavedValue<double>("btn-x")),
                            static_cast<float>(mod->getSavedValue<double>("btn-y")));
        } else {
            g_mainPos = ccp(win.width * 0.94f, win.height * 0.3f);
        }
    }
    g_mainPos.x = std::clamp(g_mainPos.x, size * 0.5f, std::max(size * 0.5f, win.width - size * 0.5f));
    g_mainPos.y = std::clamp(g_mainPos.y, size * 0.5f, std::max(size * 0.5f, win.height - size * 0.5f));
    g_listBtn->setPosition(g_mainPos);

    auto opacity = static_cast<GLubyte>(
        std::clamp(mod->getSettingValue<double>("button-opacity"), 10.0, 100.0) * 2.55);
    g_listBtn->setOpacity(g_touchBtn == 2 && g_touchId != -1 ? 255 : opacity);
    // green while the phone keyboard is on
    g_listBtn->setColor(g_kbOn ? ccColor3B{90, 255, 120} : ccColor3B{255, 255, 255});
}

static void saveMainPos() {
    auto mod = Mod::get();
    mod->setSavedValue<double>("btn-x", g_mainPos.x);
    mod->setSavedValue<double>("btn-y", g_mainPos.y);
    (void)mod->saveData();
}

static int buttonAt(CCTouch* touch) {
    if (!g_listBtn || !g_listBtn->isVisible() || !g_listBtn->getParent()) return 0;
    auto local = g_listBtn->getParent()->convertToNodeSpace(touch->getLocation());
    float radius = g_listBtn->getContentSize().width * g_listBtn->getScale() / 2.f + 6.f;
    return ccpDistance(local, g_listBtn->getPosition()) <= radius ? 2 : 0;
}

$on_game(Loaded) {
    g_listBtn = CCSprite::create("list-button.png"_spr);
    if (!g_listBtn) {
        log::error("failed to load the button image");
        return;
    }
    OverlayManager::get()->addChild(g_listBtn);
    g_listBtn->setZOrder(100);
    loadOverlays();
    applyButtons();

    auto mod = Mod::get();
    listenForSettingChanges<bool>("show-button", [](bool) { applyButtons(); }, mod);
    listenForSettingChanges<bool>("hide-in-level", [](bool) { applyButtons(); }, mod);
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

        // never leave a key stuck down if the touch is gone
        if ((g_holdOn || g_spamOn) && g_ovTouchId == -1) stopOverlayKeys();

        // spam mode: alternate key down / key up
        if (g_spamOn) {
            g_spamTimer += dt;
            if (g_spamTimer >= spamHalfPeriod()) {
                g_spamTimer = 0.f;
                g_spamDown = !g_spamDown;
                postKey(g_spamKey,
                        g_spamDown ? KeyboardInputData::Action::Press : KeyboardInputData::Action::Release,
                        g_spamMods);
            }
        }

        static int frames = 0;
        if (++frames % 6 != 0 || !g_listBtn) return;

        bool inLevel = PlayLayer::get() != nullptr || LevelEditorLayer::get() != nullptr;
        bool changed = inLevel != g_inLevel;
        g_inLevel = inLevel;

        bool paused = false;
        if (inLevel) {
            auto scene = CCDirector::sharedDirector()->getRunningScene();
            paused = scene && (scene->getChildByType<PauseLayer>(0) != nullptr ||
                               scene->getChildByType<EditorPauseLayer>(0) != nullptr);
        }
        if (paused != g_paused) changed = true;
        g_paused = paused;

        // a text field of the game took the keyboard over: our keyboard is gone
        bool hasDelegate = imeHasDelegate();
        if (hasDelegate && !g_hadDelegate && g_kbOn) {
            g_kbOn = false;
            changed = true;
        }
        g_hadDelegate = hasDelegate;

        if (changed) applyButtons();
        refreshOverlays();
    }
};

// Overlay buttons are in front of everything, also of the menus of other mods:
// they get the touches FIRST (the main button below gets them last).
class $modify(KKTouchOverlays, CCTouchDispatcher) {
    static void onModify(auto& self) {
        // almost the smallest number: before other mods, but AFTER zCb Live, so a
        // touch on the zCb menu goes to the menu and not to an overlay behind it
        (void)self.setHookPriority("cocos2d::CCTouchDispatcher::touches",
                                   static_cast<int32_t>(std::numeric_limits<int32_t>::min()) + 1000);
    }

    void touches(CCSet* set, CCEvent* event, unsigned int type) {
        // type: 0 = began, 1 = moved, 2 = ended, 3 = cancelled
        if (set && (!g_ovs.empty() || g_ovTouchId != -1)) {
            std::vector<CCTouch*> consumed;
            for (CCSetIterator it = set->begin(); it != set->end(); ++it) {
                auto touch = static_cast<CCTouch*>(*it);
                if (!touch) continue;

                // overlay buttons: drag to move, tap to press the keybind
                if (type == 0 && g_ovTouchId == -1 ) {
                    int oi = overlayAt(touch);
                    if (oi >= 0) {
                        g_ovTouchId = touch->getID();
                        g_ovIndex = oi;
                        g_ovDragging = false;
                        g_ovCancelled = false;
                        g_ovDragStart = touch->getLocation();
                        g_ovPosStart = ccp(g_ovs[oi].def.x, g_ovs[oi].def.y);
                        consumed.push_back(touch);
                        refreshOverlays();

                        // hold / spam start as soon as the finger touches the overlay
                        int mode = overlayMode(g_ovs[oi].def.modID, g_ovs[oi].def.key);
                        if (mode == 1) startHold(oi);
                        else if (mode == 2) startSpam(oi);
                        continue;
                    }
                } else if (g_ovTouchId != -1 && touch->getID() == g_ovTouchId) {
                    consumed.push_back(touch);
                    bool valid = g_ovIndex >= 0 && g_ovIndex < static_cast<int>(g_ovs.size());
                    int mode = valid ? overlayMode(g_ovs[g_ovIndex].def.modID, g_ovs[g_ovIndex].def.key) : 0;
                    if (type == 1) {
                        auto loc = touch->getLocation();
                        // hold / spam need a bigger move, so a shaky finger does not let go
                        float threshold = mode != 0 ? 40.f : 10.f;
                        if (!g_ovDragging && !g_ovCancelled && ccpDistance(loc, g_ovDragStart) > threshold) {
                            if (g_ovDragOn) g_ovDragging = true;
                            else g_ovCancelled = true; // dragging is off: a swipe does nothing
                            stopOverlayKeys(); // moving the overlay / swiping lets go of the key
                        }
                        if (g_ovDragging && valid) {
                            auto pos = g_ovPosStart + (loc - g_ovDragStart);
                            g_ovs[g_ovIndex].def.x = pos.x;
                            g_ovs[g_ovIndex].def.y = pos.y;
                            refreshOverlays();
                        }
                    } else {
                        int index = g_ovIndex;
                        bool tap = type == 2 && !g_ovDragging && !g_ovCancelled && mode == 0;
                        bool moved = g_ovDragging;
                        g_ovTouchId = -1;
                        g_ovIndex = -1;
                        g_ovDragging = false;
                        g_ovCancelled = false;
                        stopOverlayKeys(); // finger lifted: key up / stop spamming
                        refreshOverlays();
                        if (moved) saveOverlays();
                        if (tap) pressOverlay(index);
                    }
                    continue;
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

// touches on the floating buttons must not reach the game
class $modify(KKTouchDispatcher, CCTouchDispatcher) {
    // Run after the hooks of the other mods: menus of other mods (Eclipse, ZCB Live,
    // ...) take their touches first, so a tap on their menu never reaches the
    // button of this mod that is hidden behind it.
    static void onModify(auto& self) {
        (void)self.setHookPriority("cocos2d::CCTouchDispatcher::touches", Priority::Late);
    }

    void touches(CCSet* set, CCEvent* event, unsigned int type) {
        // type: 0 = began, 1 = moved, 2 = ended, 3 = cancelled
        if (set && g_listBtn && g_listBtn->isVisible()) {
            std::vector<CCTouch*> consumed;
            for (CCSetIterator it = set->begin(); it != set->end(); ++it) {
                auto touch = static_cast<CCTouch*>(*it);
                if (!touch) continue;

                if (type == 0) {
                    if (g_touchId == -1) {
                        if (int btn = buttonAt(touch)) {
                            g_touchId = touch->getID();
                            g_touchBtn = btn;
                            g_dragging = false;
                            g_dragStart = touch->getLocation();
                            g_posStart = g_mainPos;
                            consumed.push_back(touch);
                            applyButtons();
                        }
                    }
                } else if (g_touchId != -1 && touch->getID() == g_touchId) {
                    consumed.push_back(touch);
                    if (type == 1) {
                        if (g_touchBtn == 2) {
                            auto loc = touch->getLocation();
                            if (!g_dragging && ccpDistance(loc, g_dragStart) > 10.f) g_dragging = true;
                            if (g_dragging) {
                                g_mainPos = g_posStart + (loc - g_dragStart);
                                applyButtons();
                            }
                        }
                    } else {
                        int btn = g_touchBtn;
                        bool released = type == 2 && !g_dragging && buttonAt(touch) == btn;
                        bool wasDragging = g_dragging;
                        g_touchId = -1;
                        g_touchBtn = 0;
                        g_dragging = false;
                        applyButtons();
                        if (wasDragging) saveMainPos();
                        if (released) {
                            if (btn == 2) openList();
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
