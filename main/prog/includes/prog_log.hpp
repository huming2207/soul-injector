#pragma once

#include <atomic>
#include <cstdint>

#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <manage.pb.h>
#include <pb.h>

class on9rstore;

/**
 * Production log: one record per programming run plus on9rstore's boot
 * records, kept on the log volume (storage_media) until the host collects them.
 *
 * Entries are never overwritten before the host acknowledges them. A run is
 * only admitted when check_space() says its record will fit, so a finished
 * run can always be recorded. A failed write stops further runs until the
 * device restarts and the store recovers.
 *
 * Thread safety: the programming task adds records, the SIDP service task
 * reads, acknowledges and sets the time; on9rstore locks its own state.
 */
class prog_log
{
public:
    static prog_log *instance()
    {
        static prog_log _instance;
        return &_instance;
    }

    prog_log(prog_log const &) = delete;
    void operator=(prog_log const &) = delete;

    /** Open the store on the log volume storage_media mounted. */
    esp_err_t init();

    /**
     * ESP_OK when the record of one more run fits. ESP_ERR_INVALID_STATE
     * while the SD card in use is lost (storage_media::usable()),
     * ESP_ERR_NO_MEM while the host must collect the log first, ESP_FAIL
     * after a failed write.
     */
    esp_err_t check_space();

    /** Record a finished run. */
    void add_run(const si_manage_RunRecord &record);

    /** Set the clock for this boot; later calls in the same boot are ignored. */
    esp_err_t set_time(uint64_t utc_ms);

    uint64_t utc_ms() const; // 0 until set_time() this boot

    /** Encode the entries after @p after_id that fit in @p out as LogReadResponse. */
    esp_err_t read(uint64_t after_id, pb_ostream_t &out);

    /** Mark entries up to @p up_to_id collected, then write any held record. */
    esp_err_t ack(uint64_t up_to_id);

    void get_info(si_manage_DeviceInfo &info);

private:
    prog_log() = default;

    esp_err_t read_entry(uint64_t after_id, si_manage_LogEntry &entry);
    bool has_unacked_run();
    static void convert_boot_record(si_manage_LogEntry &entry);

    on9rstore *store = nullptr;
    bool on_flash = false;
    // On the internal flash: a run the host hasn't acknowledged may be in the
    // log. Changed by the programming task (add_run) and the SIDP task (ack)
    // under flag_lock.
    bool flash_unacked = false;
    SemaphoreHandle_t flag_lock = nullptr;
    StaticSemaphore_t flag_lock_buf = {};
    bool time_set = false; // SIDP service task only
    int64_t anchor_us = 0;
    uint64_t anchor_utc_ms = 0;
    std::atomic<bool> write_failed = false;

    /** on9rstore entry type of an encoded RunRecord. */
    static const constexpr uint16_t ENTRY_RUN = 1;
    static const constexpr char *TAG = "prog_log";
};
