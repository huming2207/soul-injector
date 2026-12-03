#include "storage_media.hpp"

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <unistd.h>

#include <driver/sdmmc_host.h>
#include <esp_ext_part_tables.h>
#include <esp_log.h>
#include <esp_mbr.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <esp_rom_crc.h>
#include <esp_vfs_fat.h>
#include <nvs.h>
#include <sdkconfig.h>

namespace
{
    // At the root of the log volume: says the card was set up by this probe
    struct card_marker {
        char magic[8];
        uint32_t layout_version;
        char serial[32];
        uint32_t crc; // of everything before it
    };

    constexpr char MARKER_MAGIC[8] = {'S', 'I', 'C', 'A', 'R', 'D', '\0', '\0'};

    // Tried in turn: a card that fails at high speed may still work at default speed
    constexpr int CARD_FREQS_KHZ[] = {SDMMC_FREQ_HIGHSPEED, SDMMC_FREQ_DEFAULT, SDMMC_FREQ_DEFAULT};
    constexpr uint32_t CARD_RETRY_MS = 100;

    // The SD driver's tags: every try to start a card that isn't there, or is
    // half in, logs errors
    constexpr const char *SDMMC_TAGS[] = {"sdmmc_init", "sdmmc_common", "sdmmc_sd", "sdmmc_io", "sdmmc_req", "SD_TRANS", "SD_HOST"};

    bool is_fat_type(uint8_t type)
    {
        return type == ESP_EXT_PART_TYPE_FAT12 || type == ESP_EXT_PART_TYPE_FAT16 || type == ESP_EXT_PART_TYPE_FAT32;
    }

    uint32_t marker_crc(const card_marker &m)
    {
        return esp_rom_crc32_le(0, reinterpret_cast<const uint8_t *>(&m), offsetof(card_marker, crc));
    }
} // namespace

esp_err_t storage_media::init(const char *probe_serial, si_ui *ui)
{
    serial = probe_serial;
    card_lock = xSemaphoreCreateMutexStatic(&card_lock_buf);

    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        size_t len = sizeof(last_format);
        if (nvs_get_blob(nvs, KEY_FORMAT_RESULT, &last_format, &len) != ESP_OK || len != sizeof(last_format)) {
            last_format = {};
        }
        nvs_close(nvs);
    }
    flash_unacked = read_flash_log_unacked();

#if CONFIG_SI_SD_CARD
    esp_err_t ret = start_card();
    run_requested_format(ui);
    if (ret == ESP_OK) {
        check_card();
    }

    if (state == card_state::ready && !flash_unacked) {
        active_medium = medium::sd_card;
        ESP_LOGI(TAG, "init: jobs and log on the SD card");
        return ESP_OK;
    }
    if (state == card_state::ready) {
        ESP_LOGW(TAG, "init: the internal flash log holds runs the host hasn't collected: using the internal flash");
    }
    unmount_card();
    stop_card();
#else
    (void)ui;
#endif

    active_medium = medium::internal_flash;
    return mount_flash();
}

esp_err_t storage_media::start_host()
{
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4; // the board has its own pull-ups

    esp_err_t ret = sdmmc_host_init();
    ret = ret ?: sdmmc_host_init_slot(SDMMC_HOST_SLOT_0, &slot);
    if (ret != ESP_OK) {
        sdmmc_host_deinit();
        return ret;
    }
    card_started = true;
    return ESP_OK;
}

esp_err_t storage_media::start_card()
{
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0; // the IO MUX pins GPIO20-25 the module brings out as SD_*

    esp_err_t ret = ESP_OK;
    for (size_t i = 0; i < std::size(CARD_FREQS_KHZ); i++) {
        // Each attempt from a started host: a failed one leaves it changed (see start_lost_card())
        ret = start_host();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "start_card: SD host init failed: 0x%x %s", ret, esp_err_to_name(ret));
            state = card_state::failed;
            card_error = ret;
            return ret;
        }
        host.max_freq_khz = CARD_FREQS_KHZ[i];
        ret = sdmmc_card_init(&host, &card);
        if (ret == ESP_OK) {
            card_identified = true;
            ESP_LOGI(
                TAG, "start_card: %s, %llu MiB, %d kHz", card.cid.name, (unsigned long long)card.csd.capacity * card.csd.sector_size / (1024 * 1024),
                card.real_freq_khz
            );
            return ESP_OK;
        }
        ESP_LOGW(TAG, "start_card: attempt %u at %d kHz: 0x%x %s", (unsigned)(i + 1), CARD_FREQS_KHZ[i], ret, esp_err_to_name(ret));
        stop_card();
        vTaskDelay(pdMS_TO_TICKS(CARD_RETRY_MS));
    }

    // A missing card doesn't answer at all; anything else answered something
    state = ret == ESP_ERR_TIMEOUT ? card_state::absent : card_state::failed;
    card_error = state == card_state::failed ? ret : ESP_OK;
    return ret;
}

void storage_media::stop_card()
{
    if (!card_started) {
        return;
    }
    sdmmc_host_deinit(); // removes the slot too
    card_started = false;
}

bool storage_media::compute_layout(layout &out) const
{
    // An MBR addresses 2^32 sectors (2 TiB); the rest of a larger card stays unused
    uint64_t sectors = static_cast<uint64_t>(card.csd.capacity);
    if (sectors > UINT32_MAX) {
        sectors = UINT32_MAX;
    }

    const uint64_t align = ALIGN / SECTOR_SIZE;
    const uint64_t end = sectors / align * align;
    const uint64_t log_count = LOG_PARTITION_SIZE / SECTOR_SIZE;
    const uint64_t jobs_first = align;
    if (end < jobs_first + MIN_JOBS_SIZE / SECTOR_SIZE + log_count) {
        return false;
    }

    out.jobs_first = jobs_first;
    out.log_first = end - log_count;
    out.log_count = log_count;
    out.jobs_count = out.log_first - jobs_first;
    return true;
}

void storage_media::read_card_id(const sdmmc_card_t &from, card_id &out)
{
    memset(&out, 0, sizeof(out));
    out.manufacturer = static_cast<uint32_t>(from.cid.mfg_id);
    out.oem = static_cast<uint32_t>(from.cid.oem_id);
    memcpy(out.name, from.cid.name, sizeof(out.name));
    out.serial = static_cast<uint32_t>(from.cid.serial);
    out.sectors = static_cast<uint64_t>(from.csd.capacity);
}

esp_err_t storage_media::check_card()
{
    if (card.csd.sector_size != SECTOR_SIZE) {
        ESP_LOGE(TAG, "check_card: %d-byte sectors are not supported", card.csd.sector_size);
        state = card_state::failed;
        card_error = ESP_ERR_NOT_SUPPORTED;
        return card_error;
    }
    whole_card.init(&card, card_lock, &card_away, 0, static_cast<uint64_t>(card.csd.capacity));

    layout l = {};
    if (!compute_layout(l)) {
        ESP_LOGE(TAG, "check_card: the card is too small");
        state = card_state::failed;
        card_error = ESP_ERR_INVALID_SIZE;
        return card_error;
    }

    // The card is known now: it may be formatted at the host's request
    while (format_token == 0) {
        format_token = (static_cast<uint64_t>(esp_random()) << 32) | esp_random();
    }

    state = card_state::not_set_up;
    card_error = check_partition_table(l);
    if (card_error != ESP_OK) {
        ESP_LOGW(TAG, "check_card: not this probe's partition table: 0x%x %s", card_error, esp_err_to_name(card_error));
        return card_error;
    }

    jobs_volume.init(&card, card_lock, &card_away, l.jobs_first, l.jobs_count - JOURNAL_RESERVE / SECTOR_SIZE);
    log_volume.init(&card, card_lock, &card_away, l.log_first, l.log_count);
    card_error = mount_card();
    if (card_error != ESP_OK) {
        ESP_LOGW(TAG, "check_card: cannot mount the volumes: 0x%x %s", card_error, esp_err_to_name(card_error));
        return card_error;
    }

    const esp_err_t ret = check_marker();
    if (ret == ESP_OK) {
        state = card_state::ready;
    } else if (ret == ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "check_card: the card was set up by another probe");
        state = card_state::other_probe;
    } else {
        ESP_LOGW(TAG, "check_card: no marker: 0x%x %s", ret, esp_err_to_name(ret));
        card_error = ret;
    }
    if (state != card_state::ready) {
        unmount_card();
    }
    return ret;
}

esp_err_t storage_media::check_partition_table(const layout &expect)
{
    esp_ext_part_list_t list = {};
    esp_err_t ret = esp_mbr_bdl_read(whole_card.handle(), &list, nullptr);
    if (ret != ESP_OK) {
        esp_ext_part_list_deinit(&list);
        return ret;
    }

    // Exactly the two partitions of this layout, in slots 1 and 2
    size_t count = 0;
    bool match = (list.flags & ESP_EXT_PART_LIST_FLAG_LOSSY) == 0;
    for (esp_ext_part_list_item_t *item = esp_ext_part_list_item_head(&list); item != nullptr; item = esp_ext_part_list_item_next(item)) {
        const esp_ext_part_t &p = item->info;
        count++;
        if (p.slot == 1) {
            match = match && p.address == expect.jobs_first * SECTOR_SIZE && p.size == expect.jobs_count * SECTOR_SIZE;
        } else if (p.slot == 2) {
            match = match && p.address == expect.log_first * SECTOR_SIZE && p.size == expect.log_count * SECTOR_SIZE;
        } else {
            match = false;
        }
        match = match && is_fat_type(p.type);
    }
    esp_ext_part_list_deinit(&list);
    return match && count == 2 ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t storage_media::mount_card()
{
    esp_vfs_fat_mount_config_t cfg = {
        .format_if_mount_failed = false, // only ever formatted when the host asks
        .max_files = 10,
        .allocation_unit_size = 0,
        .disk_status_check_enable = false,
        .use_one_fat = false,
    };
    esp_err_t ret = esp_vfs_fat_bdl_mount(DATA_PATH, jobs_volume.handle(), &cfg);
    if (ret != ESP_OK) {
        return ret;
    }

    cfg.max_files = 4;
    ret = esp_vfs_fat_bdl_mount(LOG_PATH, log_volume.handle(), &cfg);
    if (ret != ESP_OK) {
        esp_vfs_fat_bdl_unmount(DATA_PATH, jobs_volume.handle());
        return ret;
    }
    card_mounted = true;
    return ESP_OK;
}

void storage_media::unmount_card()
{
    if (!card_mounted) {
        return;
    }
    esp_vfs_fat_bdl_unmount(LOG_PATH, log_volume.handle());
    esp_vfs_fat_bdl_unmount(DATA_PATH, jobs_volume.handle());
    card_mounted = false;
}

esp_err_t storage_media::check_marker()
{
    card_marker m = {};
    FILE *f = fopen(MARKER_PATH, "rb");
    if (f == nullptr) {
        return ESP_ERR_NOT_FOUND;
    }
    const bool read = fread(&m, 1, sizeof(m), f) == sizeof(m);
    fclose(f);

    if (!read || memcmp(m.magic, MARKER_MAGIC, sizeof(m.magic)) != 0 || m.crc != marker_crc(m)) {
        return ESP_ERR_INVALID_CRC;
    }
    if (m.layout_version != LAYOUT_VERSION) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    m.serial[sizeof(m.serial) - 1] = '\0';
    return strcmp(m.serial, serial) == 0 ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t storage_media::write_marker()
{
    card_marker m = {};
    memcpy(m.magic, MARKER_MAGIC, sizeof(m.magic));
    m.layout_version = LAYOUT_VERSION;
    strlcpy(m.serial, serial, sizeof(m.serial));
    m.crc = marker_crc(m);

    // Created at its full size in one run, then written in place
    unlink(MARKER_PATH);
    if (esp_vfs_fat_create_contiguous_file(LOG_PATH, MARKER_PATH, sizeof(m), true) != ESP_OK) {
        return ESP_FAIL;
    }
    FILE *f = fopen(MARKER_PATH, "r+b");
    if (f == nullptr) {
        return ESP_FAIL;
    }
    bool ok = fwrite(&m, 1, sizeof(m), f) == sizeof(m);
    ok = fflush(f) == 0 && fsync(fileno(f)) == 0 && ok;
    ok = fclose(f) == 0 && ok;
    return ok ? ESP_OK : ESP_FAIL;
}

esp_err_t storage_media::mount_flash()
{
    esp_vfs_fat_mount_config_t cfg = {
        .format_if_mount_failed = true,
        .max_files = 10,
        .allocation_unit_size = 0,
        .disk_status_check_enable = false,
        .use_one_fat = false,
    };
    esp_err_t ret = esp_vfs_fat_spiflash_mount_rw_wl(DATA_PATH, "data", &cfg, &flash_data_wl);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "mount_flash: cannot mount %s: 0x%x %s", DATA_PATH, ret, esp_err_to_name(ret));
        return ret;
    }

    cfg.max_files = 4;
    ret = esp_vfs_fat_spiflash_mount_rw_wl(LOG_PATH, "log", &cfg, &flash_log_wl);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "mount_flash: cannot mount %s: 0x%x %s", LOG_PATH, ret, esp_err_to_name(ret));
    }
    return ret;
}

ui_screens::storage storage_media::ready_note() const
{
#if CONFIG_SI_SD_CARD
    if (active_medium == medium::sd_card) {
        return ui_screens::storage::sd_card;
    }
    switch (state) {
    case card_state::absent:
        return ui_screens::storage::internal_flash;
    case card_state::ready:
        // flash_unacked follows the log: after the host collects it, a restart moves to the card
        return flash_unacked ? ui_screens::storage::card_waits_for_log : ui_screens::storage::card_needs_restart;
    case card_state::not_set_up:
        return ui_screens::storage::card_not_set_up;
    case card_state::other_probe:
        return ui_screens::storage::card_other_probe;
    case card_state::failed:
        break;
    }
    return ui_screens::storage::card_failed;
#else
    return ui_screens::storage::no_card_slot;
#endif
}

bool storage_media::usable()
{
    if (active_medium != medium::sd_card) {
        return true;
    }
    if (lost.load() != ui_screens::card_loss::none) {
        return false;
    }
    xSemaphoreTake(card_lock, portMAX_DELAY);
    const esp_err_t ret = sdmmc_get_status(&card);
    if (ret != ESP_OK) {
        card_away = true;
        host_needs_restart = true; // a transfer cut off by the card leaving can leave the controller stuck
    }
    xSemaphoreGive(card_lock);
    if (ret == ESP_OK) {
        return true;
    }
    auto was = ui_screens::card_loss::none;
    if (lost.compare_exchange_strong(was, ui_screens::card_loss::removed)) {
        ESP_LOGE(TAG, "the SD card doesn't answer: 0x%x %s", ret, esp_err_to_name(ret));
    }
    return false;
}

void storage_media::watch()
{
    if (active_medium != medium::sd_card) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (now - last_watch_us < WATCH_PERIOD_MS * 1000LL) {
        return;
    }
    last_watch_us = now;

    switch (lost.load()) {
    case ui_screens::card_loss::none:
        usable();
        break;
    case ui_screens::card_loss::removed:
    case ui_screens::card_loss::other_card:
        start_lost_card();
        break;
    case ui_screens::card_loss::writes_lost:
        break; // only a restart helps
    }
}

void storage_media::start_lost_card()
{
    esp_log_level_t levels[std::size(SDMMC_TAGS)];
    for (size_t i = 0; i < std::size(SDMMC_TAGS); i++) {
        levels[i] = esp_log_level_get(SDMMC_TAGS[i]);
        esp_log_level_set(SDMMC_TAGS[i], ESP_LOG_NONE);
    }

    // A card put back was powered off: it needs the whole start again, at the
    // settings the first start ended with. sdmmc_card_init() expects the host
    // as start_host() leaves it: 1-bit bus, probing clock, controller idle.
    // Only a restart of the host gets it back there (the driver can't set the
    // bus back to 1 bit), and a restart allocates, so it is done only when the
    // host was changed: after the loss, and after an attempt that a card
    // answered. With no card in, an attempt fails before any data moves and
    // changes nothing. The default host flags make sdmmc_card_init() allocate
    // nothing.
    xSemaphoreTake(card_lock, portMAX_DELAY);
    esp_err_t host_ret = ESP_OK;
    if (host_needs_restart) {
        stop_card();
        host_ret = start_host();
        host_needs_restart = host_ret != ESP_OK;
    }
    auto outcome = ui_screens::card_loss::removed;
    if (host_ret == ESP_OK) {
        const esp_err_t ret = sdmmc_card_init(&card.host, &found_card);
        bool same = false;
        if (ret == ESP_OK) {
            card_id was = {}, now = {};
            read_card_id(card, was);
            read_card_id(found_card, now);
            same = memcmp(&was, &now, sizeof(was)) == 0;
            outcome = same ? ui_screens::card_loss::none : ui_screens::card_loss::other_card;
        }
        // A write refused or failed while the card was out left FatFS or the
        // log store holding what the card doesn't: only a restart checks them
        if (same && (jobs_volume.write_failed() || log_volume.write_failed())) {
            outcome = ui_screens::card_loss::writes_lost;
        }
        if (outcome == ui_screens::card_loss::none) {
            card = found_card; // its new address and bus settings
            card_away = false;
        }
        // rca is set once a card answers CMD3. The commands before it move no
        // data and leave the host's bus width and clock alone; the ones after
        // it don't
        host_needs_restart = !same && found_card.rca != 0;
    }
    xSemaphoreGive(card_lock);

    for (size_t i = 0; i < std::size(SDMMC_TAGS); i++) {
        esp_log_level_set(SDMMC_TAGS[i], levels[i]);
    }

    if (host_ret != ESP_OK) {
        ESP_LOGE(TAG, "SD host restart failed: 0x%x %s", host_ret, esp_err_to_name(host_ret));
        return;
    }
    if (lost.exchange(outcome) == outcome) {
        return;
    }
    switch (outcome) {
    case ui_screens::card_loss::none:
        ESP_LOGI(TAG, "the SD card is back: in use again");
        break;
    case ui_screens::card_loss::removed:
        ESP_LOGW(TAG, "no SD card answers");
        break;
    case ui_screens::card_loss::other_card:
        ESP_LOGW(TAG, "another SD card is in: not used");
        break;
    case ui_screens::card_loss::writes_lost:
        ESP_LOGE(TAG, "the SD card is back, but a write failed while it was out: restart to use it");
        break;
    }
}

void storage_media::log_geometry(uint64_t *segment_size, uint32_t *segment_count, uint32_t *anchor_count) const
{
    const bool sd = active_medium == medium::sd_card;
    *segment_size = sd ? LOG_SEGMENT_SIZE : 0;
    *segment_count = sd ? LOG_SEGMENT_COUNT : 0;
    *anchor_count = sd ? LOG_ANCHOR_COUNT : 0;
}

void storage_media::get_info(si_manage_StorageInfo &info) const
{
    info.medium = active_medium == medium::sd_card ? si_manage_StorageMedium_STORAGE_SD_CARD : si_manage_StorageMedium_STORAGE_INTERNAL_FLASH;
    switch (state) {
    case card_state::absent:
        info.card = si_manage_CardState_CARD_ABSENT;
        break;
    case card_state::ready:
        info.card = si_manage_CardState_CARD_READY;
        break;
    case card_state::not_set_up:
        info.card = si_manage_CardState_CARD_NOT_SET_UP;
        break;
    case card_state::other_probe:
        info.card = si_manage_CardState_CARD_OTHER_PROBE;
        break;
    case card_state::failed:
        info.card = si_manage_CardState_CARD_FAILED;
        break;
    }
    info.card_error = card_error;
    if (card_identified) {
        // start_lost_card() copies the card back in under the lock
        xSemaphoreTake(card_lock, portMAX_DELAY);
        static_assert(sizeof(info.card_name) >= sizeof(card.cid.name), "the CID name must fit");
        memcpy(info.card_name, card.cid.name, sizeof(card.cid.name));
        info.card_name[sizeof(info.card_name) - 1] = '\0';
        info.card_manufacturer = static_cast<uint32_t>(card.cid.mfg_id);
        info.card_serial = static_cast<uint32_t>(card.cid.serial);
        info.card_bytes = static_cast<uint64_t>(card.csd.capacity) * card.csd.sector_size;
        xSemaphoreGive(card_lock);
    }
    switch (lost.load()) {
    case ui_screens::card_loss::none:
        info.card_loss = si_manage_CardLoss_LOSS_NONE;
        break;
    case ui_screens::card_loss::removed:
        info.card_loss = si_manage_CardLoss_LOSS_REMOVED;
        break;
    case ui_screens::card_loss::other_card:
        info.card_loss = si_manage_CardLoss_LOSS_OTHER_CARD;
        break;
    case ui_screens::card_loss::writes_lost:
        info.card_loss = si_manage_CardLoss_LOSS_WRITES_LOST;
        break;
    }
    info.flash_log_unacked = flash_unacked.load();
    info.format_token = format_token;
    info.last_format = static_cast<si_manage_FormatResult>(last_format.result);
    info.last_format_error = last_format.error;
}

esp_err_t storage_media::request_format(uint64_t token)
{
    if (format_token == 0 || token != format_token) {
        return ESP_ERR_INVALID_ARG;
    }

    card_id id = {};
    read_card_id(card, id);
    nvs_handle_t nvs;
    esp_err_t ret = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = nvs_set_blob(nvs, KEY_FORMAT_REQUEST, &id, sizeof(id));
    ret = ret ?: nvs_commit(nvs);
    nvs_close(nvs);
    if (ret == ESP_OK) {
        ESP_LOGW(TAG, "request_format: the SD card %s is formatted at the next boot", card.cid.name);
    }
    return ret;
}

bool storage_media::read_flash_log_unacked()
{
    nvs_handle_t nvs;
    uint8_t value = 1;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        nvs_get_u8(nvs, KEY_FLASH_UNACKED, &value);
        nvs_close(nvs);
    }
    // Never written: an older firmware kept the log. Assume runs are waiting
    // until prog_log has looked.
    return value != 0;
}

void storage_media::set_flash_log_unacked(bool unacked)
{
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) {
        return;
    }
    uint8_t stored = 2; // neither 0 nor 1: not written yet
    nvs_get_u8(nvs, KEY_FLASH_UNACKED, &stored);
    if (stored != (unacked ? 1 : 0)) {
        nvs_set_u8(nvs, KEY_FLASH_UNACKED, unacked ? 1 : 0);
        nvs_commit(nvs);
    }
    nvs_close(nvs);
    flash_unacked = unacked;
}
