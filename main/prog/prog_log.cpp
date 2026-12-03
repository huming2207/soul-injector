#include "prog_log.hpp"

#include <cstring>
#include <new>

#include <esp_log.h>
#include <esp_timer.h>
#include <on9rstore.hpp>
#include <pb_encode.h>

#include "storage_media.hpp"

static_assert(si_manage_RunRecord_size <= sizeof(si_manage_LogEntry::record.bytes), "raise LogEntry.record in manage.options");

esp_err_t prog_log::init()
{
    // storage_media has mounted this boot's log volume at LOG_PATH
    auto *media = storage_media::instance();
    flag_lock = xSemaphoreCreateMutexStatic(&flag_lock_buf);
    on_flash = media->active() == storage_media::medium::internal_flash;

    // Boot records stay small: a coredump copy would not fit a LogEntry anyway.
    on9rstore_cfg cfg = {};
    cfg.copy_coredump = false;
    cfg.protect_unacked = true;
    media->log_geometry(&cfg.segment_size, &cfg.segment_count, &cfg.time_anchor_count);
    store = new (std::nothrow) on9rstore(storage_media::LOG_PATH, &cfg);
    if (store == nullptr) {
        return ESP_ERR_NO_MEM;
    }

    auto ret = store->init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "init: store failed: 0x%x %s", ret, esp_err_to_name(ret));
        return ret;
    }

    if (on_flash) {
        // Tells storage_media whether the SD card may take over at the next boot
        flash_unacked = has_unacked_run();
        media->set_flash_log_unacked(flash_unacked);
    }
    ESP_LOGI(TAG, "init: newest %llu, acked %llu", store->get_newest_entry_id(), store->get_acked_entry_id());
    return ESP_OK;
}

bool prog_log::has_unacked_run()
{
    si_manage_LogEntry entry = si_manage_LogEntry_init_zero;
    uint64_t after_id = store->get_acked_entry_id();
    while (read_entry(after_id, entry) == ESP_OK) {
        if (entry.type == si_manage_LogEntryType_LOG_ENTRY_RUN) {
            return true;
        }
        after_id = entry.id;
    }
    return false;
}

esp_err_t prog_log::check_space()
{
    // Before the run touches the board: its record couldn't be written
    if (!storage_media::instance()->usable()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (write_failed.load()) {
        return ESP_FAIL;
    }
    return store->can_append(si_manage_RunRecord_size) ? ESP_OK : ESP_ERR_NO_MEM;
}

void prog_log::add_run(const si_manage_RunRecord &record)
{
    uint8_t encoded[si_manage_RunRecord_size] = {};
    pb_ostream_t stream = pb_ostream_from_buffer(encoded, sizeof(encoded));
    esp_err_t ret = pb_encode(&stream, si_manage_RunRecord_fields, &record) ? ESP_OK : ESP_FAIL;

    // Marked before the write, and under the lock ack() takes to clear it: a
    // run the host hasn't collected keeps the probe off the SD card, even when
    // the probe restarts during this write
    xSemaphoreTake(flag_lock, portMAX_DELAY);
    if (ret == ESP_OK && on_flash && !flash_unacked) {
        flash_unacked = true;
        storage_media::instance()->set_flash_log_unacked(true);
    }
    ret = ret ?: store->append_entry(ENTRY_RUN, encoded, stream.bytes_written, nullptr, portMAX_DELAY, true);
    xSemaphoreGive(flag_lock);
    if (ret != ESP_OK) {
        // The store state is uncertain: stop programming until a restart recovers it
        ESP_LOGE(TAG, "add_run: run %lu not recorded: 0x%x %s", record.result.run_id, ret, esp_err_to_name(ret));
        write_failed.store(true);
    }
}

esp_err_t prog_log::set_time(uint64_t utc_ms)
{
    if (utc_ms == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t ret = ESP_OK;
    if (!time_set) {
        on9rstore_def::time_anchor anchor = {};
        anchor.source_mask = on9rstore_def::TIME_SOURCE_SERVER_ESTIMATE;
        anchor.source_count = 1;
        anchor.quality = on9rstore_def::TIME_ANCHOR_QUALITY_PROVISIONAL;
        anchor.monotonic_us = esp_timer_get_time();
        anchor.utc_us = utc_ms * 1000;
        anchor.uncertainty_us = 1000000; // NTP through the host plus the USB round trip
        ret = store->append_time_anchor(anchor);
        time_set = ret == ESP_OK;
        if (time_set) {
            anchor_us = anchor.monotonic_us;
            anchor_utc_ms = utc_ms;
        }
    }

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "set_time: failed: 0x%x %s", ret, esp_err_to_name(ret));
    }
    return ret;
}

uint64_t prog_log::utc_ms() const
{
    return time_set ? anchor_utc_ms + (esp_timer_get_time() - anchor_us) / 1000 : 0;
}

void prog_log::convert_boot_record(si_manage_LogEntry &entry)
{
    on9rstore_def::boot_event event = {};
    if (entry.record.size < sizeof(event)) {
        entry.type = si_manage_LogEntryType_LOG_ENTRY_UNKNOWN;
        entry.record.size = 0;
        return;
    }

    memcpy(&event, entry.record.bytes, sizeof(event));
    si_manage_BootRecord boot = si_manage_BootRecord_init_zero;
    boot.reset_reason = event.reset_reason;
    pb_ostream_t stream = pb_ostream_from_buffer(entry.record.bytes, sizeof(entry.record.bytes));
    pb_encode(&stream, si_manage_BootRecord_fields, &boot);
    entry.record.size = stream.bytes_written;
}

esp_err_t prog_log::read_entry(uint64_t after_id, si_manage_LogEntry &entry)
{
    on9rstore_def::entry_range_cursor cursor = {};
    cursor.next_entry_id = after_id + 1;
    on9rstore_def::entry_header header = {};
    auto ret = store->read_next_entry(&cursor, entry.record.bytes, sizeof(entry.record.bytes), &header);
    // Too large for a LogEntry, or corrupt: reported as UNKNOWN so the host can acknowledge past it
    bool readable_header = (ret == ESP_ERR_INVALID_SIZE || ret == ESP_ERR_INVALID_CRC) && header.entry_id != 0;
    if (ret != ESP_OK && !readable_header) {
        return ret;
    }

    entry.id = header.entry_id;
    entry.uptime_us = header.uptime_us;
    entry.record.size = ret == ESP_OK ? header.len : 0;
    if (ret == ESP_OK && header.type == ENTRY_RUN) {
        entry.type = si_manage_LogEntryType_LOG_ENTRY_RUN;
    } else if (ret == ESP_OK && header.type == on9rstore_def::ENTRY_BOOT_EVENT) {
        entry.type = si_manage_LogEntryType_LOG_ENTRY_BOOT;
        convert_boot_record(entry);
    } else {
        entry.type = si_manage_LogEntryType_LOG_ENTRY_UNKNOWN;
        entry.record.size = 0;
    }

    on9rstore_def::entry_utc_info utc = {};
    if (store->get_entry_utc(header, &utc) == ESP_OK) {
        entry.utc_ms = utc.utc_us / 1000;
    }
    return ESP_OK;
}

esp_err_t prog_log::read(uint64_t after_id, pb_ostream_t &out)
{
    // Tag plus the longest length prefix of one LogEntry.
    constexpr size_t entry_overhead = 1 + 2;
    while (true) {
        si_manage_LogEntry entry = si_manage_LogEntry_init_zero;
        auto ret = read_entry(after_id, entry);
        if (ret == ESP_ERR_NOT_FOUND) {
            return ESP_OK;
        }
        if (ret != ESP_OK) {
            return out.bytes_written > 0 ? ESP_OK : ret;
        }

        size_t entry_len = 0;
        if (!pb_get_encoded_size(&entry_len, si_manage_LogEntry_fields, &entry) || entry_len + entry_overhead > out.max_size - out.bytes_written) {
            return ESP_OK; // The host asks again from the last ID it got.
        }

        if (!pb_encode_tag(&out, PB_WT_STRING, si_manage_LogReadResponse_entries_tag) ||
            !pb_encode_submessage(&out, si_manage_LogEntry_fields, &entry)) {
            ESP_LOGE(TAG, "read: encode failed: %s", PB_GET_ERROR(&out));
            return ESP_FAIL;
        }
        after_id = entry.id;
    }
}

esp_err_t prog_log::ack(uint64_t up_to_id)
{
    xSemaphoreTake(flag_lock, portMAX_DELAY);
    const esp_err_t ret = store->set_acked_entry_id(up_to_id);
    // Everything collected, boot records included: nothing is left behind if the SD card takes over
    if (ret == ESP_OK && on_flash && flash_unacked && store->get_acked_entry_id() >= store->get_newest_entry_id()) {
        flash_unacked = false;
        storage_media::instance()->set_flash_log_unacked(false);
    }
    xSemaphoreGive(flag_lock);
    return ret;
}

void prog_log::get_info(si_manage_DeviceInfo &info)
{
    info.log_newest_id = store->get_newest_entry_id();
    info.log_acked_id = store->get_acked_entry_id();
    info.log_full = check_space() != ESP_OK;
}
