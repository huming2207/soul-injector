#pragma once

#include <cstdint>
#include <cstddef>

// What the screen shows, as plain data. Built by ui_screens, drawn by ui_view.
// Neither depends on ESP-IDF, so tools/ui_preview renders the same screens on
// a computer.
struct ui_model
{
    enum class tone : uint8_t
    {
        neutral, // black: ready, working, debugging
        pass,    // green
        fail,    // red: the run failed
        notice,  // amber: the device needs attention, not the board
    };

    tone colour = tone::neutral;
    bool big_title = false; // pass and fail are read from across the bench
    int8_t progress = -1;   // 0 to 100, or -1 for no bar
    char header[24] = {};   // activity, in capitals: READY, PROGRAMMING, ...
    char title[40] = {};
    char detail[160] = {};

    bool operator==(const ui_model &other) const;
};

namespace ui_screens
{
    // Where jobs and the log are kept, as the READY screen says it
    enum class storage : uint8_t
    {
        no_card_slot,       // the board has none: nothing is said
        internal_flash,     // no SD card
        sd_card,
        card_not_set_up,    // the host can format it
        card_other_probe,   // set up by another probe
        card_failed,        // doesn't answer properly, or can't be used
        card_waits_for_log, // usable once the internal flash log is collected
        card_needs_restart, // usable, from the next start
    };

    // The SD card in use, lost since boot
    enum class card_loss : uint8_t
    {
        none,
        removed,     // it doesn't answer: put it back
        other_card,  // another card answers in its place
        writes_lost, // it is back, but a write failed while it was out: restart
    };

    ui_model booting();
    ui_model ready(bool watching, storage where);
    ui_model card_setup(int progress);
    ui_model card_lost(card_loss why);
    ui_model starting();
    ui_model connecting();
    ui_model erasing(int progress);
    ui_model writing(int progress);
    ui_model checking();
    ui_model finishing();
    ui_model testing(size_t done, size_t total, const char *what);
    ui_model passed(bool watching = false);
    ui_model failed(const char *title, const char *detail);
    ui_model notice(const char *title, const char *detail);
    ui_model setup();
    ui_model current(double min_ua, double max_ua, double avg_ua, const char *result);

    enum class debug_state : uint8_t
    {
        none,    // no debugger attached
        stopped, // the target is halted
        running,
        lost,    // the target stopped answering
    };
    ui_model debugging(debug_state state);

    // Shown at the right of the header.
    enum class link : uint8_t
    {
        none,
        usb,
        network,
    };
    const char *link_text(link l);

    // A script's screen (si:ui). The text is the script's; its level and what
    // the probe is doing give the colour and the header, as on the probe's own.
    enum class script_level : uint8_t
    {
        normal,    // black, the header says what the probe is doing
        attention, // amber
        error,     // red
        done,      // green
    };
    enum class activity : uint8_t
    {
        programming, // a job script, during a run
        debugging,   // an agent session's script
        watching,    // a trap's
    };
    ui_model script(script_level level, activity doing, const char *caption, const char *detail, int progress);
}
