#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include <esp_err.h>

namespace qjs_binder
{
    using cancel_fn = bool (*)();

    static constexpr size_t XFER_MAX = 4096;
    static constexpr size_t RESULTS_MAX = 359;

    struct core_state {
        bool halted;
        bool lockup;
        bool reset_seen; // the core was reset since the last poll (S_RESET_ST)
        uint32_t dfsr;   // why it halted (Cortex-M DFSR), when halted
    };

    class js_target
    {
    public:
        virtual ~js_target() = default;
        virtual esp_err_t read32(uint32_t addr, uint32_t *val) = 0;
        virtual esp_err_t write32(uint32_t addr, uint32_t val) = 0;
        virtual esp_err_t halt() = 0;
        virtual esp_err_t wait_halt() = 0;
        virtual esp_err_t reset() = 0;
        virtual esp_err_t reinit() = 0;

        virtual esp_err_t read_mem(uint32_t addr, uint8_t *buf, size_t len)
        {
            if (len != 0 && ((addr | len) & 3)) {
                return ESP_ERR_INVALID_ARG;
            }
            for (size_t i = 0; i < len; i += 4) {
                uint32_t w;
                esp_err_t ret = read32(addr + i, &w);
                if (ret != ESP_OK) {
                    return ret;
                }
                memcpy(buf + i, &w, 4);
            }
            return ESP_OK;
        }
        virtual esp_err_t write_mem(uint32_t addr, const uint8_t *buf, size_t len)
        {
            if (len != 0 && ((addr | len) & 3)) { // before any copy: an odd length would read past buf
                return ESP_ERR_INVALID_ARG;
            }
            for (size_t i = 0; i < len; i += 4) {
                uint32_t w;
                memcpy(&w, buf + i, 4);
                esp_err_t ret = write32(addr + i, w);
                if (ret != ESP_OK) {
                    return ret;
                }
            }
            return ESP_OK;
        }

        virtual esp_err_t flash_read(uint32_t addr, uint8_t *buf, size_t len) { return ESP_ERR_NOT_SUPPORTED; }
        virtual esp_err_t flash_write(uint32_t addr, const uint8_t *buf, size_t len) { return ESP_ERR_NOT_SUPPORTED; }
        virtual esp_err_t flash_erase(uint32_t addr, uint32_t count) { return ESP_ERR_NOT_SUPPORTED; }

        enum class flash_op : uint8_t { read, write, erase };
        /** Checks a flash.* call's arguments (range, alignment) before it
         *  runs, without touching the target. `len` is bytes for read and
         *  write, a count of erase sectors for erase (as in flash_erase): ESP_OK, or ESP_ERR_INVALID_ARG
         *  with what's wrong in `why` (the script gets a RangeError). Any other
         *  error fails the call as the operation itself would. */
        virtual esp_err_t flash_check(flash_op op, uint32_t addr, size_t len, char *why, size_t why_len) { return ESP_OK; }

        virtual esp_err_t call(uint32_t addr, const uint32_t args[4], uint32_t stack_top, uint32_t timeout_ms,
                               cancel_fn cancelled, uint32_t *r0)
        {
            return ESP_ERR_NOT_SUPPORTED;
        }

        virtual esp_err_t resume() { return ESP_ERR_NOT_SUPPORTED; }
        virtual esp_err_t read_reg(uint32_t id, uint32_t *val) { return ESP_ERR_NOT_SUPPORTED; } // id: DCRSR REGSEL
        virtual esp_err_t write_reg(uint32_t id, uint32_t val) { return ESP_ERR_NOT_SUPPORTED; }

        virtual esp_err_t poll_core(core_state *st) { return ESP_ERR_NOT_SUPPORTED; } // agent sessions from here on
        virtual esp_err_t set_vector_catch(uint32_t vc) { return ESP_ERR_NOT_SUPPORTED; } // DEMCR VC_* bits, others kept
        virtual esp_err_t clear_stop_cause() { return ESP_ERR_NOT_SUPPORTED; } // DFSR
    };

    struct permissions {
        bool write; // memory and core register writes, call()
        bool flash; // flash.erase(), flash.write()
        bool reset; // reset(), reinit(), 'reset' reflexes and verdicts
    };

    enum class incident_part : uint8_t { data, outcome };

    struct incident_open {
        bool watch;
        uint16_t watch_id;
        const char *name;
        const char *cause_json;
        const uint8_t *capture;
        size_t capture_len;
    };

    struct incident_hooks {        // both run on the owner task
        uint32_t (*open)(const incident_open &inc); // 0: not recorded
        void (*add)(uint32_t id, incident_part part, const char *json, size_t len);
    };

    struct session_config {
        permissions perms;
        bool fault_regs;                     // the target has CFSR, HFSR... (ARMv7-M and up)
        void (*notify)(uint32_t newest_seq); // new events; any task, must not block
        const incident_hooks *incidents;
        uint32_t throttle_hold_ms;           // a throttled watch's hold, then the core runs; 0: until resumed
    };

    // What a script may put on the probe's screen (si:ui): a caption, a detail
    // and a progress bar in one of four levels, drawn in the probe's own
    // layout. Text is printable ASCII, what the screen's fonts have.
    enum class ui_level : uint8_t {
        normal,    // black: work in progress
        attention, // amber: someone should look
        error,     // red
        done,      // green
    };

    static constexpr size_t UI_CAPTION_MAX = 39;
    static constexpr size_t UI_DETAIL_MAX = 159;

    struct ui_screen {
        ui_level level;
        const char *caption; // 1 to UI_CAPTION_MAX bytes
        const char *detail;  // 0 to UI_DETAIL_MAX bytes, at most one '\n'
        int8_t progress;     // 0 to 100, or -1 for no bar
    };

    struct ui_hooks { // JS task; must not block
        // Shows it, or says in why what doesn't fit (the strings are only valid during the call)
        bool (*show)(const ui_screen &screen, char *why, size_t why_len);
        void (*progress)(int8_t percent); // the shown screen's bar; nothing once it's gone
        void (*clear)();                  // the probe's own screen again
    };

    enum class script_outcome : uint8_t { ok, error, pending, stopped };

    struct script_result {
        script_outcome outcome;
        bool truncated;
        const char *value; // eval: the result as JSON
        const char *error;
        const char *stack;
    };

    static constexpr size_t EVENT_KIND_MAX = 11;
    static constexpr size_t EVENT_JSON_MAX = 767;
    static constexpr size_t RESULT_VALUE_MAX = 4095;
    static constexpr size_t RESULT_ERROR_MAX = 191;
    static constexpr size_t RESULT_STACK_MAX = 1023;
    static constexpr size_t INCIDENT_DATA_MAX = 8191;

    struct event_out {
        uint32_t seq;
        uint64_t uptime_us;
        uint32_t capture_id;
        char kind[EVENT_KIND_MAX + 1];
        char json[EVENT_JSON_MAX + 1];
    };

    enum class hook : uint8_t {
        pre_program = 0,    // export async function preProgram(ctx)
        post_program = 1,   // export async function postProgram(ctx)
        test = 2,           // export async function test(ctx), replaces the job's self tests
        on_fail = 3,        // export async function onFail(ctx, stage, err), run with run_on_fail()
    };

    struct run_info {
        const char *job_name;
        const char *variant;
        const char *family;
        bool network;       // the job lets the script use esp:ws (CONFIG_SI_JS_NETWORK)
    };

    struct engine_info {
        const char *version; // QuickJS-NG version, "" when scripts can't run
        uint32_t arena_kb;
        bool network;        // CONFIG_SI_JS_NETWORK
    };

    class js_host
    {
    public:
        static js_host *instance();

        engine_info engine() const;

        esp_err_t init();

        // Before init(): where si:ui draws. Without it, si:ui accepts what it's
        // given and shows nothing (a probe without a screen).
        void set_ui(const ui_hooks *hooks);

        esp_err_t begin_run(const char *path, const uint8_t *pinned_sha256, const run_info &info);

        esp_err_t begin_run(const uint8_t *blob, size_t len, const uint8_t *pinned_sha256, const run_info &info);

        bool has_hook(hook h) const; // exported, and the runtime can still run it

        // The run's module exported it, whether or not its runtime is still alive:
        // a hook that's due but can't run any more (the runtime died in between)
        // must fail the run, not be skipped.
        bool exports_hook(hook h) const;

        esp_err_t run_hook(hook h, js_target &target, uint32_t timeout_ms, cancel_fn cancelled);

        esp_err_t run_on_fail(const char *stage, const char *reason, js_target &target, uint32_t timeout_ms,
                              cancel_fn cancelled); // keeps last_error(); reason nullptr: the script's error

        void end_run();

        bool last_script(uint8_t sha256[32], bool *pinned) const;

        void forget_last_script();

        const char *last_results() const;

        void progress(const char *stage, int pct);

        const char *last_error() const;

        esp_err_t begin_session(const session_config &cfg); // the calling task owns the target until end_session()

        esp_err_t session_run(const uint8_t *blob, size_t len, uint32_t timeout_ms, js_target &target); // replaces the runtime

        // session_run() without the wait, for an owner that mustn't stop serving
        // others meanwhile: keep calling session_service(), and
        // session_poll_result() until it says the top level has an outcome
        // (last_script_result()) or give_up (pending from then on).
        esp_err_t session_start(const uint8_t *blob, size_t len, uint32_t *token);
        bool session_poll_result(uint32_t token, bool give_up, js_target &target);

        esp_err_t session_eval(const uint8_t *blob, size_t len, uint32_t timeout_ms, js_target &target);

        void session_stop(js_target &target);

        void session_service(js_target &target, uint32_t wait_ms); // serve calls, watches; call it often

        void end_session(js_target &target);

        bool in_session() const;

        bool session_running() const;

        // The runtime's module (session_run/session_start) ended its top level with
        // an error, maybe long after it started: whatever loop it ran is gone, the
        // runtime and its watches aren't. Cleared when a new runtime starts.
        bool module_failed() const;

        bool target_lost() const;

        bool refuses(const uint8_t sha256[32]) const; // the device crashed while it ran, this boot

        script_result last_script_result() const;

        size_t read_events(uint32_t after_seq, event_out *out, size_t max, uint32_t *newest_seq, uint32_t *dropped);

        esp_err_t read_capture(uint32_t id, uint32_t offset, uint8_t *buf, size_t cap, size_t *len, uint32_t *total);

        js_host(js_host const &) = delete;
        void operator=(js_host const &) = delete;

    private:
        js_host() = default;
    };
} // namespace qjs_binder
