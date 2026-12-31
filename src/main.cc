// xlogin — Pre-session login greeter for FreeBSD-X (core session component,
// sibling of xserver/xshell — not a user app bundle)
//
// Launched by LoginService at compositor start (before xshell).
// is_shell=true → highest compositor priority; exclusive input routing.
// Sends LoginOpcode::Register on connect so compositor routes all input here.
// Lists users via LoginOpcode::ListUsers, authenticates via LoginOpcode::Authenticate.
// Or by PIN (xserver/pin.h), for someone who has one and may use it now: AuthenticatePin,
// sent once all its digits are typed; else the password, saying why when the PIN can't be.
// On AuthResult{success_=1}: _exit(0) — LoginService will spawn xshell.
//
// The people who can sign in are listed (no name to type): one is chosen, with their
// picture and the password. In the corner: the keyboard's layout, accessibility (high
// contrast, bigger text) and Sleep, Restart, Shut Down (the power service's, as the
// desktop's are). After wrong passwords it says how long till the next try.

#include "xkit/widget.h"
#include "xkit/application.h"
#include "xkit/xbus_client.h"
#include "xkit/audio_player.h"
#include "xkit/sign_in.h"
#include "xkit/translator.h"
#include "xkit/local_time.h"
#include "xserver/pin.h"
#include "shared/icons.h"
#include "shared/protocol.h"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

using namespace fbx::xkit;
using namespace fbx::xkit::signin;
using namespace fbx::shared;

namespace {

// A row in a list or menu: what it shows starts at the left, as in other menus.
std::shared_ptr<ButtonWidget> listButton(Widgets what, std::function<void()> pressed, float width, float gap) {
    auto row = std::make_shared<FlexRow>(std::move(what));
    row->setGap(gap);
    row->setCrossAxisAlignment(CrossAxisAlignment::Center);
    row->setFixedSize(width - 16, 0);
    auto b = std::make_shared<ButtonWidget>(row, std::move(pressed));
    b->setPadding(8);
    b->setBorderRadius(radius::control);
    b->setFixedSize(width, 0);
    b->setBackgroundColor(kTransparent);
    return b;
}

std::string currentTime() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    ::localtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%H:%M", &tm);
    return buf;
}

std::string currentDate() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    ::localtime_r(&t, &tm);
    return localTime(tm, "%A, %B %e", kMonthDay | kWeekday, false);   // ("12월 22일 화요일" in Korean)
}

// The layouts Settings offers (apps/Settings.xapp/src/moved.cc), the commonest.
struct Layout { const char* code; const char* variant; const char* name; };
constexpr Layout kLayouts[] = {
    {"us", "", "English (US)"}, {"gb", "", "English (UK)"}, {"kr", "", "Korean"}, {"jp", "", "Japanese"},
    {"de", "", "German"}, {"fr", "", "French"}, {"es", "", "Spanish"}, {"it", "", "Italian"},
    {"us", "dvorak", "English (US, Dvorak)"},
};

XBusClient* g_xbus = nullptr;   // (the UI thread's)

template <typename T>
void tell(const char* service, uint32_t op, const T& what) {
    if (g_xbus) g_xbus->Call(service, op, {reinterpret_cast<const uint8_t*>(&what), sizeof(what)}, nullptr);
}

struct Person { std::string login, name; bool signed_in = false; };

struct Greeter {
    std::vector<Person> people;
    size_t chosen = 0;
    std::shared_ptr<FlexColumn> face, others, popup;
    std::shared_ptr<TextWidget> name, signed_in, clock, date, layout_code;
    std::shared_ptr<Password> password;
    std::shared_ptr<ButtonWidget> other_way;   // "Use my password instead", and back
    unsigned pin_digits = 0;   // the chosen one's PIN, while that's what's asked for; 0: the password
    unsigned may_digits = 0;   // ... while one may be tried at all
    std::function<void(const std::string&)> try_pin;   // (an empty one asks)
    std::shared_ptr<SwitchWidget> contrast, bigger;
    std::string open_popup;   // "", "keyboard", "access", "power"

    void choose(size_t i) {
        if (i >= people.size()) return;
        chosen = i;
        face->clearChildren();
        face->addChild(fbx::xkit::signin::face(people[i].login, people[i].name, 168));
        name->setText(people[i].name);
        // Theirs is open, behind: the password brings it back as they left it.
        signed_in->setText(people[i].signed_in ? tr("Signed in") : "");
        password->clear();
        may_digits = 0;
        usePin(0);
        if (try_pin) try_pin("");   // (may theirs be used? the answer says how many digits)
        // The others, at the bottom left (not when there's only the one).
        others->clearChildren();
        if (people.size() > 1) {
            for (size_t k = 0; k < people.size(); ++k) {
                std::shared_ptr<Widget> who = text(people[k].name, textSize(TextRole::Subtitle));
                if (people[k].signed_in) {
                    auto both = std::make_shared<FlexColumn>(Widgets{who, text(tr("Signed in"), textSize(TextRole::Body), kSoft)});
                    both->setGap(2);
                    who = both;
                }
                auto b = listButton({fbx::xkit::signin::face(people[k].login, people[k].name, 36), who},
                                    [this, k] { choose(k); }, 260, 10);
                b->setBackgroundColor(k == chosen ? kGlass : kTransparent);
                const char* says = people[k].signed_in ? (k == chosen ? "{0}, signed in, chosen" : "{0}, signed in")
                                                       : (k == chosen ? "{0}, chosen" : "{0}");
                b->setAccessibilityLabel(trf(says, {people[k].name}));
                others->addChild(b);
            }
        }
        password->field->focus();
        XApplication::requestFrame();
    }

    // (keep: what's typed stays, when the answer to "may a PIN be tried?" comes after a key.)
    void usePin(unsigned digits, bool keep = false) {
        pin_digits = digits;
        if (!keep) password->field->setText("");
        password->field->setPlaceholder(tr(digits ? "PIN" : "Password"));
        other_way->setText(tr(digits ? "Use my password instead" : "Use my PIN instead"));
        other_way->setVisibility(may_digits > 0);
        XApplication::requestFrame();
    }
    void pinAnswer(int32_t r, bool tried) {
        namespace pn = fbx::xserver::pin;
        if (const unsigned d = pn::digitsOf(r)) {
            may_digits = d;
            if (!tried) {
                usePin(d, true);
                // Typed already, all of it (a quick hand, before the answer): tried now.
                if (const std::string t = password->field->text(); t.size() == d && pn::valid(t) && try_pin) try_pin(t);
            }
            return;
        }
        if (tried && r == pn::kWrong) { password->refused(tr("That PIN isn't right"), 0); return; }
        const pn::Verdict v = pn::fromAnswer(r);
        if (v.may == pn::May::Wait) { password->refused(tr("That PIN isn't right"), v.wait_s); return; }
        may_digits = 0;
        usePin(0, !tried);   // (only asked: what's typed meanwhile is the password's start)
        if (const char* why = pn::why(v.may); *why) password->say(tr(why));
    }

    void show(const std::string& which) {
        open_popup = open_popup == which ? "" : which;
        popup->clearChildren();
        popup->setVisibility(!open_popup.empty());
        auto line = [](std::shared_ptr<Widget> a, std::shared_ptr<Widget> b) {
            auto r = std::make_shared<FlexRow>(Widgets{a, b});
            r->setFixedSize(260, 0);
            r->setCrossAxisAlignment(CrossAxisAlignment::Center);
            r->setMainAxisAlignment(MainAxisAlignment::SpaceBetween);
            return r;
        };
        if (open_popup == "keyboard") {
            popup->addChild(text(tr("Keyboard layout"), textSize(TextRole::Subtitle), kSoft));
            for (const Layout& l : kLayouts) {
                auto b = listButton({text(tr(l.name), textSize(TextRole::Subtitle))}, [this, &l] {
                    KeymapRequest r{};
                    std::strncpy(r.layout_, l.code, sizeof(r.layout_) - 1);
                    std::strncpy(r.variant_, l.variant, sizeof(r.variant_) - 1);
                    tell("com.freebsdx.Keymap", static_cast<uint32_t>(KeymapOpcode::SetLayout), r);
                    showLayout(l.code);
                    show("");
                }, 260, 0);
                b->setBackgroundColor(kTransparent);
                b->setAccessibilityLabel(tr(l.name));
                popup->addChild(b);
            }
        } else if (open_popup == "access") {
            popup->addChild(text(tr("Accessibility"), textSize(TextRole::Subtitle), kSoft));
            popup->addChild(line(text(tr("High contrast"), textSize(TextRole::Subtitle)), contrast));
            popup->addChild(line(text(tr("Bigger text"), textSize(TextRole::Subtitle)), bigger));
        } else if (open_popup == "power") {
            auto act = [this](const char* sign, const char* word, std::function<void()> f) {
                auto b = listButton({text(sign, textSize(TextRole::Subtitle)), text(tr(word), textSize(TextRole::Subtitle))}, [this, f] { show(""); f(); }, 200, 8);
                b->setAccessibilityLabel(tr(word));
                return b;
            };
            popup->addChild(act(ICON_SLEEP, "Sleep", [] { if (g_xbus) g_xbus->Call("com.freebsdx.Power", static_cast<uint32_t>(PowerOpcode::Suspend), {}, nullptr); }));
            popup->addChild(act(ICON_RESET, "Restart", [] { if (g_xbus) g_xbus->Call("com.freebsdx.Power", static_cast<uint32_t>(PowerOpcode::Reboot), {}, nullptr); }));
            popup->addChild(act(ICON_POWER, "Shut Down", [] { if (g_xbus) g_xbus->Call("com.freebsdx.System", 0x02u, {}, nullptr); }));
        }
        if (open_popup.empty()) password->field->focus();
        XApplication::requestFrame();
    }

    void showLayout(const std::string& code) {
        std::string up = code.empty() ? "US" : code;
        for (char& c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        layout_code->setText(up);
        XApplication::requestFrame();
    }
};

std::shared_ptr<Widget> anchored(std::shared_ptr<Widget> w, StackAnchor a, float top, float right, float bottom, float left) {
    w->setStackAnchor(a);
    w->setMargin(top, right, bottom, left);
    return w;
}

}  // namespace

// Over the wallpaper, in either theme (as the desktop's icons): a dark veil over it, light
// words on that, and a dark glass for the pop-ups. The name under the picture keeps its
// display size.
constexpr Color kNoWallpaper{0.05f, 0.05f, 0.08f, 1.0f}, kScrim{0.0f, 0.0f, 0.0f, 0.50f}, kPopup{0.10f, 0.11f, 0.14f, 0.96f};

int main(int /*argc*/, char** /*argv*/) {
    auto g = std::make_shared<Greeter>();

    // ── In the middle: the chosen one ─────────────────────────────────────────
    g->face = std::make_shared<FlexColumn>();
    g->face->addChild(picture("", 168));
    g->name = text("", textSize(TextRole::Display));
    g->signed_in = text("", textSize(TextRole::Subtitle), kSoft);
    g->password = std::make_shared<Password>([gp = g.get()](const std::string& pw) {
        if (gp->people.empty() || !g_xbus) return;
        if (gp->pin_digits && fbx::xserver::pin::valid(pw)) { gp->try_pin(pw); return; }
        LoginAuthRequest req{};
        std::strncpy(req.username_, gp->people[gp->chosen].login.c_str(), sizeof(req.username_) - 1);
        std::strncpy(req.password_, pw.c_str(), sizeof(req.password_) - 1);
        gp->password->say(tr("Signing in…"));
        g_xbus->Call("com.freebsdx.Login", static_cast<uint32_t>(LoginOpcode::Authenticate),
                     {reinterpret_cast<const uint8_t*>(&req), sizeof(req)}, [gp](const XBusMessage& resp) {
            LoginAuthResult r{};
            std::memcpy(&r, resp.payload_, sizeof(r));
            if (r.success_) ::_exit(0);   // LoginService starts the desktop. (Not exit(): the clock's thread still runs)
            gp->password->refused(tr(r.too_many_ ? "As many people are signed in as can be. Ask someone to sign out."
                                     : r.locked_out_ ? "Too many tries" : "That password isn't right"), r.retry_after_s_);
        });
        ::explicit_bzero(req.password_, sizeof(req.password_));
    });
    // The PIN: tried once all its digits are typed (no Enter needed).
    g->try_pin = [gp = g.get()](const std::string& pin) {
        if (gp->people.empty() || !g_xbus) return;
        LoginAuthRequest req{};
        std::strncpy(req.username_, gp->people[gp->chosen].login.c_str(), sizeof(req.username_) - 1);
        std::strncpy(req.password_, pin.c_str(), sizeof(req.password_) - 1);
        const bool tried = !pin.empty();
        const std::string who = gp->people[gp->chosen].login;
        if (tried) gp->password->say(tr("Signing in…"));
        g_xbus->Call("com.freebsdx.Login", static_cast<uint32_t>(LoginOpcode::AuthenticatePin),
                     {reinterpret_cast<const uint8_t*>(&req), sizeof(req)}, [gp, tried, who](const XBusMessage& resp) {
            LoginAuthResult r{};
            std::memcpy(&r, resp.payload_, sizeof(r));
            if (r.success_) ::_exit(0);   // (as for the password)
            if (gp->people.empty() || gp->people[gp->chosen].login != who) return;   // (another chosen since)
            if (r.too_many_) { gp->password->refused(tr("As many people are signed in as can be. Ask someone to sign out."), 0); return; }
            if (tried && r.pin_ == fbx::xserver::pin::kRight) { gp->password->say(""); return; }
            gp->pinAnswer(r.pin_, tried);
        });
        ::explicit_bzero(req.password_, sizeof(req.password_));
    };
    g->password->field->setOnChanged([gp = g.get()](const std::string& t) {
        if (gp->pin_digits && t.size() == gp->pin_digits && fbx::xserver::pin::valid(t) && !gp->password->waiting())
            gp->try_pin(t);
    });
    g->other_way = std::make_shared<ButtonWidget>(tr("Use my password instead"), [gp = g.get()] {
        gp->usePin(gp->pin_digits ? 0 : gp->may_digits);
        gp->password->field->focus();
    });
    g->other_way->setVisibility(false);
    auto middle = std::make_shared<FlexColumn>(Widgets{g->face, std::make_shared<Spacer>(0, 6), g->name, g->signed_in, std::make_shared<Spacer>(0, 14),
                                                       g->password->all, g->other_way, std::make_shared<Spacer>(0, 60)});
    middle->setGap(6);
    middle->setCrossAxisAlignment(CrossAxisAlignment::Center);

    // ── Bottom left: the others; bottom right: the time and the corner buttons ─
    g->others = std::make_shared<FlexColumn>();
    g->others->setGap(4);
    g->clock = text(currentTime(), textSize(TextRole::Title), kSoft);
    g->date = text(currentDate(), textSize(TextRole::Body), kSoft);
    auto when = std::make_shared<FlexColumn>(Widgets{g->clock, g->date});
    when->setCrossAxisAlignment(CrossAxisAlignment::End);
    g->layout_code = text("US", textSize(TextRole::Body));
    auto kb_row = std::make_shared<FlexRow>(Widgets{text(ICON_KEYBOARD, textSize(TextRole::Subtitle)), g->layout_code});
    kb_row->setGap(6);
    kb_row->setCrossAxisAlignment(CrossAxisAlignment::Center);
    auto kb = std::make_shared<ButtonWidget>(kb_row, [gp = g.get()] { gp->show("keyboard"); });
    kb->setFixedSize(76, 44);
    kb->setBorderRadius(radius::pill(44));
    kb->setBackgroundColor(kGlass);
    kb->setAccessibilityLabel(tr("Keyboard layout"));
    auto corner = std::make_shared<FlexRow>(Widgets{when, std::make_shared<Spacer>(8, 0), kb,
        roundButton(ICON_ACCESSIBILITY, tr("Accessibility"), [gp = g.get()] { gp->show("access"); }),
        roundButton(ICON_POWER, tr("Power"), [gp = g.get()] { gp->show("power"); })});
    corner->setGap(10);
    corner->setCrossAxisAlignment(CrossAxisAlignment::Center);

    g->contrast = std::make_shared<SwitchWidget>(false, [](bool on) {
        AccessibilityToggleRequest r{};
        r.enabled_ = on ? 1u : 0u;
        tell("com.freebsdx.A11ySettings", static_cast<uint32_t>(AccessibilitySettingsOpcode::SetHighContrast), r);
    });
    g->contrast->setAccessibilityLabel(tr("High contrast"));
    g->bigger = std::make_shared<SwitchWidget>(false, [](bool on) {
        AccessibilityFontRequest r{};
        r.preset_ = on ? 2u : 1u;
        tell("com.freebsdx.A11ySettings", static_cast<uint32_t>(AccessibilitySettingsOpcode::SetFontSize), r);
    });
    g->bigger->setAccessibilityLabel(tr("Bigger text"));
    g->popup = std::make_shared<FlexColumn>();
    g->popup->setGap(6);
    g->popup->setPadding(14);
    g->popup->setBorderRadius(radius::card);
    g->popup->setBackgroundColor(kPopup);
    g->popup->setVisibility(false);

    // Background stack: dark fallback → wallpaper slot → scrim → the rest
    auto wallpaper_bg = std::make_shared<ContainerWidget>(nullptr);
    wallpaper_bg->setBackgroundColor(kNoWallpaper);
    wallpaper_bg->setFixedSize(10000.0f, 10000.0f);
    auto wallpaper_slot = std::make_shared<FlexColumn>(Widgets{});
    wallpaper_slot->setFixedSize(10000.0f, 10000.0f);
    auto scrim = std::make_shared<ContainerWidget>(nullptr);
    scrim->setBackgroundColor(kScrim);
    scrim->setFixedSize(10000.0f, 10000.0f);

    // (The middle column goes straight into the Stack: in a ContainerWidget it was 0x0.)
    auto root = std::make_shared<StackWidget>(Widgets{wallpaper_bg, wallpaper_slot, scrim, middle,
        anchored(g->others, StackAnchor::BottomLeft, 0, 0, 28, 28), anchored(corner, StackAnchor::BottomRight, 0, 28, 26, 0),
        anchored(g->popup, StackAnchor::BottomRight, 0, 28, 84, 0)});
    root->setAlignment(Alignment::Center);

    XApplication::setOnShortcut([gp = g.get()](const InputMessage& m) {
        gp->password->keyed(m);
        if (m.type_ == InputEventType::KeyPress && m.value_a_ == 1 && !gp->open_popup.empty()) { gp->show(""); return true; }   // Esc
        return false;
    });

    // Told when the display is dark, all night maybe: nothing is laid out or drawn then (the
    // password's caret blinked for nobody), and all as it is by now once it's lit.
    XApplication::setOnShown([](bool) {});
    XApplication::setMayRest();
    return XApplication::Run(root, "/tmp/freebsdx.sock",
                             /*sandboxed=*/false, /*is_shell=*/true,
        [g, wallpaper_slot](XBusClient& xbus) {
            XApplication::setTitle(tr("Login"));
            g_xbus = &xbus;

            // The desktop's answer says whether the start-up sound is to be played: once,
            // for the first sign-in screen since the computer started, unless it's off in
            // Settings. (Kept: a sound stops with its player.)
            xbus.Call("com.freebsdx.Login", static_cast<uint32_t>(LoginOpcode::Register), {}, [&xbus](const XBusMessage& m) {
                uint32_t play = 0;
                std::memcpy(&play, m.payload_, sizeof(play));
                if (play != 1) return;
                // Made on a thread of its own (a third of a second), played from this one.
                std::thread([&xbus] {
                    try {
                        auto dawn = std::make_shared<std::vector<int16_t>>(fbx::xkit::AudioPlayer::startupSound());
                        static fbx::xkit::AudioPlayer* sound = nullptr;   // (the drawing thread's)
                        XApplication::post([&xbus, dawn] {
                            static fbx::xkit::AudioPlayer player(xbus);
                            sound = &player;
                            (void)player.play(*dawn);
                        });
                        // Over, its stream is closed: not left open, silent, for as long as
                        // the sign-in screen is there (it would stay among what's playing).
                        std::this_thread::sleep_for(std::chrono::milliseconds(dawn->size() / 2 * 1000 / 44100 + 1000));
                        XApplication::post([] { if (sound) sound->stop(); });
                    } catch (...) {}   // (no memory for it: no sound)
                }).detach();
            });

            static const ImageFitMode kFitMap[] = {ImageFitMode::Cover, ImageFitMode::Contain, ImageFitMode::Stretch, ImageFitMode::Center};
            xbus.Call("com.freebsdx.Wallpaper", static_cast<uint32_t>(WallpaperOpcode::GetWallpaper), {},
                [wallpaper_slot](const XBusMessage& resp) {
                    WallpaperSetRequest r{};
                    std::memcpy(&r, resp.payload_, sizeof(r));
                    if (r.path_[0]) {
                        auto img = std::make_shared<ImageWidget>(std::string(r.path_));
                        img->setFixedSize(10000.0f, 10000.0f);
                        img->setFitMode(kFitMap[r.fit_mode_ < 4 ? r.fit_mode_ : 0]);
                        wallpaper_slot->addChild(img);
                    }
                });

            // As they are: the layout, high contrast, the text's size.
            xbus.Call("com.freebsdx.Keymap", static_cast<uint32_t>(KeymapOpcode::GetLayout), {}, [gp = g.get()](const XBusMessage& m) {
                KeymapRequest r{};
                std::memcpy(&r, m.payload_, sizeof(r));
                r.layout_[sizeof(r.layout_) - 1] = '\0';
                gp->showLayout(r.layout_);
            });
            xbus.Call("com.freebsdx.A11ySettings", static_cast<uint32_t>(AccessibilitySettingsOpcode::GetSettings), {}, [gp = g.get()](const XBusMessage& m) {
                AccessibilityQuickSettings s{};
                std::memcpy(&s, m.payload_, sizeof(s));
                gp->contrast->setValue(s.high_contrast_ != 0);
                gp->bigger->setValue(s.font_size_preset_ >= 2);
                XApplication::requestFrame();
            });

            // The people: one page each, then one that isn't (they aren't replies).
            auto found = std::make_shared<std::vector<Person>>();
            xbus.OnBroadcast([gp = g.get(), found](const XBusMessage& msg) {
                if (std::strncmp(msg.service_name_, "com.freebsdx.Login", sizeof(msg.service_name_)) != 0 ||
                    msg.opcode_ != static_cast<uint32_t>(LoginOpcode::UsersPage)) return;
                LoginUsersPage p{};
                std::memcpy(&p, msg.payload_, sizeof(p));
                p.username_[sizeof(p.username_) - 1] = p.display_name_[sizeof(p.display_name_) - 1] = '\0';
                if (p.valid_) { found->push_back({p.username_, p.display_name_[0] ? p.display_name_ : p.username_, p.signed_in_ != 0}); return; }
                gp->people = std::move(*found);
                found->clear();
                // The one this desktop is started for, else the first.
                const char* me = ::getenv("USER");
                const auto it = std::ranges::find_if(gp->people, [me](const Person& q) { return me && q.login == me; });
                gp->choose(it == gp->people.end() ? 0 : static_cast<size_t>(it - gp->people.begin()));
            });
            xbus.Call("com.freebsdx.Login", static_cast<uint32_t>(LoginOpcode::ListUsers), {}, nullptr);

            // Once a second, on the UI thread: the clock, and the wait after wrong passwords.
            // (Drawn again only when one of them says something else: asked for each second, the
            // window looked for changes ten times a second all night, on a dark screen too.)
            std::thread([gp = g.get()] {
                while (true) {
                    std::this_thread::sleep_for(std::chrono::seconds(1));
                    XApplication::post([gp] {
                        bool changed = gp->password->waiting();   // (its last second, too)
                        if (const std::string t = currentTime(); t != gp->clock->text()) {
                            gp->clock->setText(t);
                            gp->date->setText(currentDate());
                            changed = true;
                        }
                        gp->password->second();
                        if (changed) XApplication::requestFrame();
                    });
                }
            }).detach();
        });
}
