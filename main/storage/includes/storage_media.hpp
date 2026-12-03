#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include <esp_err.h>
#include <ff.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <manage.pb.h>
#include <sdmmc_cmd.h>
#include <wear_levelling.h>

#include "sd_region.hpp"
#include "ui_model.hpp"

class si_ui;

/**
 * Where jobs and the production log are kept this boot: the SD card or the
 * internal flash.
 *
 * There is no card-detect pin, so the card is looked for once, at boot. It is
 * used when it answers, carries this probe's layout and marker, and the
 * internal flash log holds no run the host hasn't acknowledged (those would
 * otherwise never be collected). Otherwise the internal flash is used. Either
 * way the job volume is mounted at /data and the log volume at /log.
 *
 * Card layout (MBR, partitions 4 MiB aligned):
 *   1: jobs, FAT, from 4 MiB to the log partition; the last JOURNAL_RESERVE
 *      bytes are left out of the volume for a journal later
 *   2: production log, FAT, LOG_PARTITION_SIZE at the end of the card; holds
 *      the on9rstore files and the marker (probe serial, layout version)
 *
 * A card is only formatted when the host asks (request_format()), and then at
 * the next boot, before anything has the card open.
 *
 * While the card is in use, watch() checks every second that it still
 * answers. When it doesn't, the card is lost: runs are refused (usable()),
 * reads and writes on its volumes fail without reaching the bus, the screen
 * says so, and watch() tries to start the card again every second. The same
 * card coming back (same CID) is used again, unless a write to it failed or
 * was refused meanwhile: the volumes may then not hold what FatFS and the log
 * store think, and only a restart, which checks them, makes it usable again.
 * The probe never moves to the internal flash while running.
 *
 * Thread safety: init() runs once at boot. watch() runs in one task (the
 * bootstrap task). usable() and loss() may be called from any task; card
 * commands take the card's mutex. request_format() and
 * set_flash_log_unacked() touch NVS only.
 */
class storage_media
{
public:
    enum class medium : uint8_t {
        internal_flash,
        sd_card,
    };

    enum class card_state : uint8_t {
        absent,      // nothing answered
        ready,       // this probe's card
        not_set_up,  // no partition table, another layout, or no marker
        other_probe, // set up by another Soul Injector
        failed,      // answered, but could not be identified or read
    };

    static storage_media *instance()
    {
        static storage_media _instance;
        return &_instance;
    }

    storage_media(storage_media const &) = delete;
    void operator=(storage_media const &) = delete;

    /**
     * Look for the card, run a requested format and mount this boot's volumes.
     * NVS must be up. @p probe_serial must stay valid; @p ui shows a format.
     */
    esp_err_t init(const char *probe_serial, si_ui *ui);

    medium active() const
    {
        return active_medium;
    }

    /** What the READY screen says about the storage. */
    ui_screens::storage ready_note() const;

    /** Whether the card in use was lost since boot. */
    ui_screens::card_loss loss() const
    {
        return lost.load();
    }

    /**
     * Whether a run may start: on the card, it answers now. A card that
     * doesn't answer is lost from then on (see watch()).
     */
    bool usable();

    /**
     * Check the card in use, or try to start a lost one again. Does nothing
     * on the internal flash, and when called again within WATCH_PERIOD_MS.
     */
    void watch();

    static const constexpr uint32_t WATCH_PERIOD_MS = 1000;

    /** on9rstore geometry for a log store created on the active medium; 0 keeps the Kconfig value. */
    void log_geometry(uint64_t *segment_size, uint32_t *segment_count, uint32_t *anchor_count) const;

    void get_info(si_manage_StorageInfo &info) const;

    /**
     * Ask for the card to be formatted at the next boot. @p token must be this
     * boot's format token from get_info(). The caller restarts the probe.
     */
    esp_err_t request_format(uint64_t token);

    /** prog_log, on the internal flash: whether its log holds runs the host hasn't acknowledged. */
    void set_flash_log_unacked(bool unacked);

    static const constexpr char DATA_PATH[] = "/data";
    static const constexpr char LOG_PATH[] = "/log";

private:
    storage_media() = default;

    /** What identifies a card: compared before a requested format runs. */
    struct card_id {
        uint32_t manufacturer;
        uint32_t oem;
        char name[8];
        uint32_t serial;
        uint64_t sectors;
    };

    struct layout {
        uint64_t jobs_first; // sectors
        uint64_t jobs_count; // the partition, journal reserve included
        uint64_t log_first;
        uint64_t log_count;
    };

    struct format_record {
        uint8_t result; // si_manage_FormatResult
        int32_t error;
    };

    /** Start the SD host and its slot: 1-bit bus and probing clock until a card is set up. */
    esp_err_t start_host();
    esp_err_t start_card();
    void stop_card();
    bool compute_layout(layout &out) const;
    static void read_card_id(const sdmmc_card_t &from, card_id &out);
    esp_err_t check_card();
    esp_err_t check_partition_table(const layout &expect);
    esp_err_t mount_card();
    void unmount_card();
    esp_err_t check_marker();
    esp_err_t mount_flash();
    void start_lost_card();

    void run_requested_format(si_ui *ui);
    esp_err_t format_card(si_ui *ui);
    esp_err_t format_volumes(si_ui *ui, const layout &l, uint8_t *work, FATFS *fs);
    esp_err_t make_volume(sd_region &region, const char *label, uint32_t cluster_size, uint8_t *work, FATFS *fs, uint8_t *fs_type_out);
    esp_err_t write_partition_table(const layout &l, uint8_t jobs_fs_type, uint8_t log_fs_type);
    esp_err_t write_marker();
    void save_format_record(uint8_t result, esp_err_t error);

    bool read_flash_log_unacked();

    medium active_medium = medium::internal_flash;
    card_state state = card_state::absent;
    esp_err_t card_error = ESP_OK;
    std::atomic<bool> flash_unacked = false; // prog_log updates it as runs are added and collected
    bool card_started = false;
    bool card_identified = false;
    bool card_mounted = false;
    uint64_t format_token = 0;
    format_record last_format = {};
    const char *serial = "";

    sdmmc_card_t card = {};
    sdmmc_card_t found_card = {}; // a card answering after the one in use was lost
    bool host_needs_restart = false; // under card_lock: the host isn't as start_host() left it
    bool card_away = false;          // under card_lock: the card in use is lost; sd_region refuses I/O
    std::atomic<ui_screens::card_loss> lost = ui_screens::card_loss::none;
    int64_t last_watch_us = 0;
    SemaphoreHandle_t card_lock = nullptr;
    StaticSemaphore_t card_lock_buf = {};
    sd_region whole_card = {};
    sd_region jobs_volume = {};
    sd_region log_volume = {};

    wl_handle_t flash_data_wl = WL_INVALID_HANDLE;
    wl_handle_t flash_log_wl = WL_INVALID_HANDLE;

    static const constexpr uint32_t LAYOUT_VERSION = 1;
    static const constexpr uint64_t ALIGN = 4ULL * 1024 * 1024;
    static const constexpr uint64_t LOG_PARTITION_SIZE = 256ULL * 1024 * 1024;
    static const constexpr uint64_t JOURNAL_RESERVE = 4ULL * 1024 * 1024;
    static const constexpr uint64_t MIN_JOBS_SIZE = 256ULL * 1024 * 1024;
    static const constexpr uint32_t JOBS_CLUSTER = 16 * 1024;
    static const constexpr uint32_t LOG_CLUSTER = 32 * 1024;
    // The SD log store: 16 files of 8 MiB, 128 MiB in all, half the partition
    static const constexpr uint64_t LOG_SEGMENT_SIZE = 8ULL * 1024 * 1024;
    static const constexpr uint32_t LOG_SEGMENT_COUNT = 16;
    static const constexpr uint32_t LOG_ANCHOR_COUNT = 512;
    static const constexpr char MARKER_PATH[] = "/log/soulinj.id";
    static const constexpr uint32_t SECTOR_SIZE = 512;
    // f_mkfs() clears the FAT in pieces of this size: larger is quicker
    static const constexpr size_t MKFS_WORK_SIZE = 32 * 1024;
    static const constexpr char KEY_FORMAT_REQUEST[] = "fmt_req";
    static const constexpr char KEY_FORMAT_RESULT[] = "fmt_res";
    static const constexpr char KEY_FLASH_UNACKED[] = "flash_unack";
    static const constexpr char NVS_NAMESPACE[] = "si_storage";
    static const constexpr char *TAG = "storage";
};
