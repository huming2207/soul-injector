#include <esp_log.h>
#include <esp_lvgl_port.h>

#include "agent_service.hpp"
#include "sidp_service.hpp"
#include "storage_media.hpp"
#include "ui_composer_279.hpp"

esp_err_t ui_composer_279::init()
{
    if (timer != nullptr) {
        return ESP_OK; // display_manager and bootstrap_fsm both call init()
    }

    if (!lvgl_port_lock(1000)) {
        ESP_LOGE(TAG, "init: can't lock LVGL");
        return ESP_ERR_TIMEOUT;
    }

    view.create(lv_screen_active());
    base = ui_screens::booting();
    view.show(base);
    timer = lv_timer_create(poll_cb, POLL_MS, this);
    lvgl_port_unlock();

    if (timer == nullptr) {
        ESP_LOGE(TAG, "init: no memory for the timer");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t ui_composer_279::post(const ui_model &model, idle kind)
{
    // A new sequence number also retires the previous screen's step_progress
    taskENTER_CRITICAL(&lock);
    pending = model;
    pending_idle = kind;
    script_active = false;
    pending_seq.fetch_add(1, std::memory_order_release);
    taskEXIT_CRITICAL(&lock);
    return ESP_OK;
}

bool ui_composer_279::display_script(ui_screens::script_level level, const char *caption, const char *detail,
                                     int8_t progress, char *why, size_t why_len)
{
    // Measured as drawn; the header doesn't change the title's or detail's room
    const ui_model model =
        ui_screens::script(level, ui_screens::activity::programming, caption, detail, progress);
    if (!ui_view::fits(model, why, why_len)) {
        return false;
    }
    taskENTER_CRITICAL(&lock);
    script = model;
    script_level = level;
    script_active = true;
    taskEXIT_CRITICAL(&lock);
    return true;
}

void ui_composer_279::set_script_progress(int8_t percent)
{
    taskENTER_CRITICAL(&lock);
    if (script_active && script.progress >= 0) { // a bar was there when the text was measured
        script.progress = percent;
    }
    taskEXIT_CRITICAL(&lock);
}

void ui_composer_279::clear_script()
{
    taskENTER_CRITICAL(&lock);
    script_active = false;
    taskEXIT_CRITICAL(&lock);
}

void ui_composer_279::set_progress(uint32_t done, uint32_t total)
{
    const uint64_t percent = total == 0 ? 100 : static_cast<uint64_t>(done) * 100 / total;
    const uint32_t seq = pending_seq.load(std::memory_order_acquire);
    step_progress.store(seq << 8 | static_cast<uint32_t>(percent > 100 ? 100 : percent), std::memory_order_relaxed);
}

void ui_composer_279::poll_cb(lv_timer_t *timer)
{
    static_cast<ui_composer_279 *>(lv_timer_get_user_data(timer))->poll();
}

void ui_composer_279::poll()
{
    const uint32_t seq = pending_seq.load(std::memory_order_acquire);
    taskENTER_CRITICAL(&lock);
    if (seq != taken_seq) {
        base = pending;
        base_idle = pending_idle;
        taken_seq = pending_seq.load(std::memory_order_relaxed);
    }
    shown_script = script_active;
    if (shown_script) {
        shown_script_level = script_level;
        shown_script_model = script;
    }
    taskEXIT_CRITICAL(&lock);

    ui_model shown = base;
    const uint32_t progress = step_progress.load(std::memory_order_relaxed);
    if (shown.progress >= 0 && (progress & 0xff) <= 100 && (progress >> 8) == (taken_seq & 0xffffff)) {
        shown.progress = static_cast<int8_t>(progress & 0xff);
    }

    // A script watching the target from agent_service is worth saying only
    // while nothing is being done to the board, and after a pass. A failure or
    // a notice keeps its instructions. READY is built again each time: what it
    // says about the storage changes when the host collects the log.
    const bool watching = agent_service::instance()->trap_has_target();
    if (base_idle == idle::ready) {
        shown = ui_screens::ready(watching, storage_media::instance()->ready_note());
    } else if (base_idle == idle::passed && watching) {
        shown = ui_screens::passed(true);
    }
    // A lost SD card stops runs, so it is said in place of READY and a pass; a
    // failure or a notice keeps its instructions
    const ui_screens::card_loss loss = storage_media::instance()->loss();
    if (loss != ui_screens::card_loss::none && base_idle != idle::no) {
        shown = ui_screens::card_lost(loss);
    }

    // An agent session or a debugger owns the target exclusively: no run can
    // be on screen meanwhile.
    const bool session = agent_service::instance()->session_open();
    if (session) {
        shown = ui_screens::debugging(ui_screens::debug_state::none);
    }

    // A script's own screen, over all of those; a debugger's below still wins
    if (shown_script) {
        ui_screens::activity doing = ui_screens::activity::programming;
        if (session) {
            doing = ui_screens::activity::debugging;
        } else if (agent_service::instance()->trap_has_target()) {
            doing = ui_screens::activity::watching;
        }
        const ui_model &s = shown_script_model;
        shown = ui_screens::script(shown_script_level, doing, s.title, s.detail, s.progress);
    }
    switch (sidp_service::debug_state()) {
    case sidp::TARGET_HALTED:
        shown = ui_screens::debugging(ui_screens::debug_state::stopped);
        break;
    case sidp::TARGET_RUNNING:
        shown = ui_screens::debugging(ui_screens::debug_state::running);
        break;
    case sidp::TARGET_LOST:
        shown = ui_screens::debugging(ui_screens::debug_state::lost);
        break;
    case sidp::TARGET_DETACHED:
        break;
    }

    view.show(shown);

    ui_screens::link link = ui_screens::link::none;
    switch (sidp_service::connected_link()) {
    case sidp_service::link::usb:
        link = ui_screens::link::usb;
        break;
    case sidp_service::link::network:
        link = ui_screens::link::network;
        break;
    case sidp_service::link::none:
        break;
    }
    view.set_link(ui_screens::link_text(link));
}

esp_err_t ui_composer_279::display_init()
{
    return post(ui_screens::ready(false, storage_media::instance()->ready_note()), idle::ready);
}

esp_err_t ui_composer_279::display_starting()
{
    return post(ui_screens::starting());
}

esp_err_t ui_composer_279::display_connecting()
{
    return post(ui_screens::connecting());
}

esp_err_t ui_composer_279::display_erase(uint8_t percentage)
{
    return post(ui_screens::erasing(percentage == UINT8_MAX ? -1 : percentage));
}

esp_err_t ui_composer_279::display_program(uint8_t percentage)
{
    return post(ui_screens::writing(percentage == UINT8_MAX ? -1 : percentage));
}

esp_err_t ui_composer_279::display_verify()
{
    return post(ui_screens::checking());
}

esp_err_t ui_composer_279::display_finishing()
{
    return post(ui_screens::finishing());
}

esp_err_t ui_composer_279::display_test(size_t done, size_t total, const char *test_msg)
{
    return post(ui_screens::testing(done, total, test_msg));
}

esp_err_t ui_composer_279::display_done()
{
    return post(ui_screens::passed(), idle::passed);
}

esp_err_t ui_composer_279::display_error(const char *header, const char *err_msg)
{
    return post(ui_screens::failed(header, err_msg));
}

esp_err_t ui_composer_279::display_notice(const char *title, const char *detail)
{
    return post(ui_screens::notice(title, detail));
}

esp_err_t ui_composer_279::display_card_setup(int8_t percent)
{
    return post(ui_screens::card_setup(percent));
}

esp_err_t ui_composer_279::display_config()
{
    return post(ui_screens::setup());
}

esp_err_t ui_composer_279::display_current(double min_ua, double max_ua, double avg_ua, const char *state, lv_color_t state_color)
{
    (void)state_color; // the screen's colours are fixed
    return post(ui_screens::current(min_ua, max_ua, avg_ua, state));
}
