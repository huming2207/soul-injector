#pragma once

#include <ui/ui_if.hpp>

#include "ui_model.hpp"

// The firmware's screen API: ui_composer plus the steps and notices the
// 2.79" UI shows. Every call returns at once from any task: none waits for
// the display, so programming and debugging never slow down for it.
class si_ui : public ui_composer
{
public:
    // A run has started: the job is being loaded and prepared.
    virtual esp_err_t display_starting() = 0;
    // The run is connecting to the board.
    virtual esp_err_t display_connecting() = 0;
    // The written firmware is being read back.
    virtual esp_err_t display_verify() = 0;
    // The job's last steps (post-program procedure or script hook) are running.
    virtual esp_err_t display_finishing() = 0;
    // The device, not the board, needs attention: no job, log full, ...
    virtual esp_err_t display_notice(const char *title, const char *detail) = 0;
    // The SD card is being formatted, at boot.
    virtual esp_err_t display_card_setup(int8_t percent) = 0;
    // Progress of the step on screen; cheap enough to call for every block written.
    virtual void set_progress(uint32_t done, uint32_t total) = 0;

    // A script's screen (si:ui) in place of the probe's, until the probe has
    // a newer one of its own or clear_script(). False, with why, when its text
    // doesn't fit; nothing changes then. progress -1: no bar.
    virtual bool display_script(ui_screens::script_level level, const char *caption, const char *detail,
                                int8_t progress, char *why, size_t why_len) = 0;
    // The script's screen's bar, when it has one.
    virtual void set_script_progress(int8_t percent) = 0;
    virtual void clear_script() = 0;
};
