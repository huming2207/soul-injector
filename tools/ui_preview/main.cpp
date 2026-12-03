// Draws every screen into an RGB565 buffer and writes it as a PPM file.
// Usage: ui_preview <output dir>

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <lvgl.h>
#include "ui_model.hpp"
#include "ui_view.hpp"

namespace
{
    constexpr int32_t W = ui_view::WIDTH;
    constexpr int32_t H = ui_view::HEIGHT;

    std::vector<uint16_t> frame(W *H);
    uint16_t draw_buf[W * H];

    void flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
    {
        const auto *src = reinterpret_cast<const uint16_t *>(px_map);
        for (int32_t y = area->y1; y <= area->y2; y++) {
            for (int32_t x = area->x1; x <= area->x2; x++) {
                frame[y * W + x] = *src++;
            }
        }
        lv_display_flush_ready(disp);
    }

    bool write_ppm(const std::string &path)
    {
        FILE *f = fopen(path.c_str(), "wb");
        if (f == nullptr) {
            return false;
        }
        fprintf(f, "P6\n%d %d\n255\n", static_cast<int>(W), static_cast<int>(H));
        for (uint16_t px : frame) {
            // Expand RGB565 the way the panel shows it: the low bits are lost.
            uint8_t rgb[3] = {static_cast<uint8_t>(((px >> 11) & 0x1f) << 3), static_cast<uint8_t>(((px >> 5) & 0x3f) << 2),
                              static_cast<uint8_t>((px & 0x1f) << 3)};
            fwrite(rgb, 1, 3, f);
        }
        fclose(f);
        return true;
    }

    struct shot {
        const char *name;
        ui_model model;
        ui_screens::link link;
    };
} // namespace

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s <output dir>\n", argv[0]);
        return 2;
    }
    const std::string out = argv[1];

    lv_init();
    lv_display_t *disp = lv_display_create(W, H);
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(disp, draw_buf, nullptr, sizeof(draw_buf), LV_DISPLAY_RENDER_MODE_FULL);
    lv_display_set_flush_cb(disp, flush);

    ui_view view;
    view.create(lv_screen_active());

    using ui_screens::link;
    const shot shots[] = {
        {"00-booting", ui_screens::booting(), link::none},
        {"01-ready", ui_screens::ready(false, ui_screens::storage::internal_flash), link::none},
        {"02-ready-usb", ui_screens::ready(false, ui_screens::storage::sd_card), link::usb},
        {"03-ready-watching", ui_screens::ready(true, ui_screens::storage::sd_card), link::network},
        {"04-starting", ui_screens::starting(), link::none},
        {"05-connecting", ui_screens::connecting(), link::none},
        {"06-erasing-chip", ui_screens::erasing(-1), link::none},
        {"07-writing", ui_screens::writing(62), link::none},
        {"08-checking", ui_screens::checking(), link::none},
        {"09-testing", ui_screens::testing(1, 4, nullptr), link::none},
        {"10-testing-script", ui_screens::testing(0, 0, "Running the job's test script"), link::none},
        {"11-pass", ui_screens::passed(), link::none},
        {"12-fail-write", ui_screens::failed("Write failed", "Could not write the firmware.\nTry again. If it fails again, set the board aside."),
         link::none},
        {"13-fail-no-board", ui_screens::failed("No board found", "Check the cable and that the board has power."), link::none},
        {"14-fail-script", ui_screens::failed("Script error", "TypeError: cannot read property 'addr' of undefined at onTest (job.js:42)"),
         link::usb},
        {"15-notice-no-job", ui_screens::notice("No job", "Send a job from the computer."), link::none},
        {"16-notice-log-full", ui_screens::notice("Log is full", "Connect to the computer to collect the log."), link::none},
        {"17-notice-cancelled", ui_screens::notice("Stopped", "The job was cancelled."), link::usb},
        {"18-debug-running", ui_screens::debugging(ui_screens::debug_state::running), link::usb},
        {"19-debug-paused", ui_screens::debugging(ui_screens::debug_state::stopped), link::usb},
        {"20-debug-lost", ui_screens::debugging(ui_screens::debug_state::lost), link::network},
        {"21-setup", ui_screens::setup(), link::none},
        {"22-current", ui_screens::current(4.2, 1510.0, 612.5, "OK"), link::none},
        {"23-finishing", ui_screens::finishing(), link::none},
        {"24-pass-watching", ui_screens::passed(true), link::network},
        {"25-agent-session", ui_screens::debugging(ui_screens::debug_state::none), link::usb},
        {"26-script-working",
         ui_screens::script(
             ui_screens::script_level::normal, ui_screens::activity::programming, "Testing the radio", "Sending 100 packets to the test station", 40
         ),
         link::none},
        {"27-script-session",
         ui_screens::script(
             ui_screens::script_level::normal, ui_screens::activity::debugging, "Measuring sleep current", "Leave the board on the fixture", -1
         ),
         link::usb},
        {"28-script-attention",
         ui_screens::script(
             ui_screens::script_level::attention, ui_screens::activity::debugging, "Press the button", "Hold the board's BOOT button for 2 seconds",
             -1
         ),
         link::usb},
        {"29-script-error",
         ui_screens::script(
             ui_screens::script_level::error, ui_screens::activity::programming, "Radio test failed",
             "No reply from the test station.\nCheck the antenna and try again.", -1
         ),
         link::none},
        {"30-script-done",
         ui_screens::script(ui_screens::script_level::done, ui_screens::activity::watching, "Calibrated", "Crystal trimmed to 32768.4 Hz", -1),
         link::network},
        {"31-ready-no-slot", ui_screens::ready(false, ui_screens::storage::no_card_slot), link::none},
        {"32-ready-card-not-set-up", ui_screens::ready(false, ui_screens::storage::card_not_set_up), link::usb},
        {"33-ready-card-other-probe", ui_screens::ready(false, ui_screens::storage::card_other_probe), link::none},
        {"34-ready-card-failed", ui_screens::ready(false, ui_screens::storage::card_failed), link::none},
        {"35-ready-collect-log", ui_screens::ready(false, ui_screens::storage::card_waits_for_log), link::usb},
        {"36-ready-restart-for-card", ui_screens::ready(true, ui_screens::storage::card_needs_restart), link::usb},
        {"37-card-setup", ui_screens::card_setup(60), link::none},
        {"38-notice-restarting", ui_screens::notice("Restarting", "To set up the SD card."), link::usb},
        {"39-notice-job-not-on-card", ui_screens::notice("No job", "The job isn't on the SD card.\nSend the job again."), link::none},
        {"40-notice-wrong-job", ui_screens::notice("Wrong job", "The SD card holds another job.\nSend the job again."), link::none},
        {"41-card-lost-removed", ui_screens::card_lost(ui_screens::card_loss::removed), link::none},
        {"42-card-lost-other-card", ui_screens::card_lost(ui_screens::card_loss::other_card), link::usb},
        {"43-card-lost-writes-lost", ui_screens::card_lost(ui_screens::card_loss::writes_lost), link::none},
    };

    int failures = 0;

    // What si:ui refuses, measured as the firmware measures it
    char why[96] = {};
    for (const shot &s : shots) {
        // A script's text, and every READY line (the storage line was written to fit)
        const bool must_fit =
            strstr(s.name, "-script-") != nullptr || strstr(s.name, "-ready") != nullptr || strstr(s.name, "-card-setup") != nullptr ||
            strstr(s.name, "-card-lost-") != nullptr;
        if (must_fit && !ui_view::fits(s.model, why, sizeof(why))) {
            fprintf(stderr, "%s doesn't fit: %s\n", s.name, why);
            failures += 1;
        }
    }
    const ui_model too_wide = ui_screens::script(ui_screens::script_level::normal, ui_screens::activity::programming,
                                                 "WWWWWWWWWWWWWWWWWWWWWWWW", "", -1);
    const ui_model three_lines = ui_screens::script(ui_screens::script_level::normal,
                                                    ui_screens::activity::programming, "Fine", "one\ntwo\nthree", -1);
    const ui_model long_line = ui_screens::script(
        ui_screens::script_level::normal, ui_screens::activity::programming, "Fine",
        "This detail line is far too long to fit on the panel in one line of text", -1);
    for (const ui_model *m : {&too_wide, &three_lines, &long_line}) {
        if (ui_view::fits(*m, why, sizeof(why))) {
            fprintf(stderr, "fits() took text that doesn't fit: '%s' / '%s'\n", m->title, m->detail);
            failures += 1;
        } else {
            printf("refused as it should be: %s\n", why);
        }
    }
    for (const shot &s : shots) {
        view.show(s.model);
        view.set_link(ui_screens::link_text(s.link));
        lv_obj_invalidate(lv_screen_active());
        lv_refr_now(disp);
        if (!write_ppm(out + "/" + s.name + ".ppm")) {
            fprintf(stderr, "can't write %s/%s.ppm\n", out.c_str(), s.name);
            failures += 1;
        }
    }
    return failures == 0 ? 0 : 1;
}
