// xlogin — Pre-session login greeter for FreeBSD-X (core session component,
// sibling of xserver/xshell — not a user app bundle)
//
// Launched by LoginService at compositor start (before xshell).
// is_shell=true → highest compositor priority; exclusive input routing.
// Sends LoginOpcode::Register on connect so compositor routes all input here.
// Lists users via LoginOpcode::ListUsers, authenticates via LoginOpcode::Authenticate.
// On AuthResult{success_=1}: std::exit(0) — LoginService will spawn xshell.

#include "xkit/widget.h"
#include "xkit/application.h"
#include "xkit/xbus_client.h"
#include "shared/protocol.h"
#include <memory>
#include <string>
#include <vector>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <functional>
#include <unistd.h>

using namespace fbx::xkit;
using namespace fbx::shared;

static std::string currentTime() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    ::localtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%H:%M", &tm);
    return buf;
}

static std::string currentDate() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    ::localtime_r(&t, &tm);
    char buf[64];
    std::strftime(buf, sizeof(buf), "%A, %B %e", &tm);
    return buf;
}

static std::string getHostname() {
    char buf[256] = {};
    ::gethostname(buf, sizeof(buf) - 1);
    return buf[0] ? buf : "freebsd-x";
}

int main(int /*argc*/, char** /*argv*/) {
    // ── Clock & date ──────────────────────────────────────────────────────────
    auto clock_w = std::make_shared<TextWidget>(currentTime(), 72.0f);
    clock_w->setColor(Color{1.0f, 1.0f, 1.0f, 1.0f});
    clock_w->setAlignment(Alignment::Center);

    auto date_w = std::make_shared<TextWidget>(currentDate(), 20.0f);
    date_w->setColor(Color{0.8f, 0.8f, 0.8f, 1.0f});
    date_w->setAlignment(Alignment::Center);

    // ── Hostname label ────────────────────────────────────────────────────────
    auto host_w = std::make_shared<TextWidget>(getHostname(), 14.0f);
    host_w->setColor(Color{0.55f, 0.55f, 0.60f, 1.0f});
    host_w->setAlignment(Alignment::Center);

    // ── Username (ID) field ───────────────────────────────────────────────────
    // Starts empty with a "username" placeholder — the user types their own
    // account. Autofocus makes it typeable immediately, without needing a click.
    auto id_input = std::make_shared<TextInputWidget>("");
    id_input->setFixedSize(280.0f, 38.0f);
    id_input->setFontSize(18.0f);
    id_input->setPlaceholder("username");
    id_input->setAutofocus(true);

    // ── Password field ────────────────────────────────────────────────────────
    auto pw_input = std::make_shared<TextInputWidget>("");
    pw_input->setFixedSize(280.0f, 38.0f);
    pw_input->setFontSize(18.0f);
    pw_input->setPlaceholder("password");
    pw_input->setPasswordMode(true);

    // ── Status label ──────────────────────────────────────────────────────────
    auto status_w = std::make_shared<TextWidget>("", 14.0f);
    status_w->setColor(Color{1.0f, 0.35f, 0.35f, 1.0f});
    status_w->setAlignment(Alignment::Center);

    // ── Sign In button (wired in on_init) ─────────────────────────────────────
    // An arrow icon rather than a text label: a rounded accent button that reads
    // as "go / submit".
    auto btn_label = std::make_shared<TextWidget>("\xE2\x86\x92", 22.0f); // U+2192 →
    btn_label->setColor(Color{1.0f, 1.0f, 1.0f, 1.0f});
    btn_label->setAlignment(Alignment::Center);
    auto signin_btn = std::make_shared<ButtonWidget>(btn_label, [](){});
    signin_btn->setFixedSize(44.0f, 44.0f);              // round: radius = size/2
    signin_btn->setBackgroundColor(Color{0.20f, 0.47f, 0.96f, 1.0f});
    signin_btn->setBorderRadius(22.0f);

    // Right-align the round icon button under the 280px-wide fields.
    auto btn_row = std::make_shared<FlexRow>(
        std::vector<std::shared_ptr<Widget>>{ signin_btn });
    btn_row->setFixedSize(280.0f, 44.0f);
    btn_row->setMainAxisAlignment(MainAxisAlignment::End);
    btn_row->setCrossAxisAlignment(CrossAxisAlignment::Center);

    // ── Layout ────────────────────────────────────────────────────────────────
    auto center_col = std::make_shared<FlexColumn>(
        std::vector<std::shared_ptr<Widget>>{
            clock_w,
            std::make_shared<Spacer>(0, 4),
            date_w,
            std::make_shared<Spacer>(0, 4),
            host_w,
            std::make_shared<Spacer>(0, 40),
            id_input,
            std::make_shared<Spacer>(0, 12),
            pw_input,
            std::make_shared<Spacer>(0, 16),
            btn_row,
            std::make_shared<Spacer>(0, 8),
            status_w,
        });
    center_col->setGap(0.0f);
    center_col->setMainAxisAlignment(MainAxisAlignment::Center);
    center_col->setCrossAxisAlignment(CrossAxisAlignment::Center);

    // Background stack: dark fallback → wallpaper slot → scrim → auth panel
    auto wallpaper_bg = std::make_shared<ContainerWidget>(nullptr);
    wallpaper_bg->setBackgroundColor(Color{0.05f, 0.05f, 0.08f, 1.0f});
    wallpaper_bg->setFixedSize(10000.0f, 10000.0f);

    auto wallpaper_slot = std::make_shared<FlexColumn>(
        std::vector<std::shared_ptr<Widget>>{});
    wallpaper_slot->setFixedSize(10000.0f, 10000.0f);

    auto scrim = std::make_shared<ContainerWidget>(nullptr);
    scrim->setBackgroundColor(Color{0.0f, 0.0f, 0.0f, 0.45f});
    scrim->setFixedSize(10000.0f, 10000.0f);

    // NOTE: center_col goes directly into the Stack. Wrapping it in a
    // ContainerWidget (a fixed-size-less RenderBox) collapsed it to 0x0, which
    // stopped the Stack from centering the login panel on screen.
    auto root = std::make_shared<StackWidget>(std::vector<std::shared_ptr<Widget>>{
        wallpaper_bg, wallpaper_slot, scrim, center_col});
    root->setAlignment(Alignment::Center);

    return XApplication::Run(root, "/tmp/freebsdx.sock",
                             /*sandboxed=*/false, /*is_shell=*/true,
        [clock_w, date_w, id_input, pw_input, status_w, signin_btn,
         wallpaper_slot](XBusClient& xbus) {
            XApplication::setTitle("Login");

            // Register with LoginService
            xbus.Call("com.freebsdx.Login",
                      static_cast<uint32_t>(LoginOpcode::Register),
                      {}, nullptr);

            // Load wallpaper from server config
            static const ImageFitMode kFitMap[] = {
                ImageFitMode::Cover, ImageFitMode::Contain,
                ImageFitMode::Stretch, ImageFitMode::Center
            };
            xbus.Call("com.freebsdx.Wallpaper",
                static_cast<uint32_t>(WallpaperOpcode::GetWallpaper), {},
                [wallpaper_slot](const XBusMessage& resp) {
                    WallpaperSetRequest r{};
                    std::memcpy(&r, resp.payload_, sizeof(r));
                    if (r.path_[0]) {
                        auto fit = kFitMap[r.fit_mode_ < 4 ? r.fit_mode_ : 0];
                        auto img = std::make_shared<ImageWidget>(std::string(r.path_));
                        img->setFixedSize(10000.0f, 10000.0f);
                        img->setFitMode(fit);
                        wallpaper_slot->addChild(img);
                    }
                });

            // Clock update on any broadcast
            xbus.OnBroadcast([clock_w, date_w](const XBusMessage& msg) {
                clock_w->setText(currentTime());
                date_w->setText(currentDate());
                (void)msg;
            });

            // Authenticate the typed username + password. LoginService verifies
            // against the system and, on success, we exit(0) so it spawns xshell.
            auto do_login = [&xbus, id_input, pw_input, status_w]() {
                std::string uname = id_input->text();
                std::string pw    = pw_input->text();
                if (uname.empty()) { status_w->setText("Enter a username"); return; }
                if (pw.empty())    { status_w->setText("Enter a password"); return; }

                LoginAuthRequest req{};
                std::strncpy(req.username_, uname.c_str(), sizeof(req.username_) - 1);
                std::strncpy(req.password_, pw.c_str(),    sizeof(req.password_) - 1);

                xbus.Call("com.freebsdx.Login",
                          static_cast<uint32_t>(LoginOpcode::Authenticate),
                          {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
                          [status_w](const XBusMessage& resp) {
                              LoginAuthResult result{};
                              std::memcpy(&result, resp.payload_, sizeof(result));
                              if (result.success_) {
                                  std::exit(0); // LoginService will spawn xshell
                              } else if (result.locked_out_) {
                                  status_w->setText("Too many attempts — locked out. Try again in "
                                                    + std::to_string(result.retry_after_s_) + "s");
                              } else if (result.retry_after_s_ > 0) {
                                  status_w->setText("Please wait "
                                                    + std::to_string(result.retry_after_s_)
                                                    + "s before retrying");
                              } else {
                                  status_w->setText("Incorrect username or password");
                              }
                          });
            };

            // Keyboard flow: Enter on the username field advances to the password
            // field; Enter on the password field (or the Sign In button) logs in.
            id_input->setOnSubmit([pw_input](const std::string&) { pw_input->focus(); });
            pw_input->setOnSubmit([do_login](const std::string&) { do_login(); });

            // Set the click handler in place — do NOT reassign *signin_btn (that
            // would reset the button's size/background/radius to defaults).
            signin_btn->setOnPressed(do_login);
        });
}
