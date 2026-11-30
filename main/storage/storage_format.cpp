// Formatting the SD card: storage_media's part that runs at boot, when the
// host asked for it with STORAGE_FORMAT.

#include "storage_media.hpp"

#include <cstdio>
#include <cstring>

#include <diskio_bdl.h>
#include <diskio_impl.h>
#include <esp_ext_part_tables.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_mbr.h>
#include <ff.h>
#include <nvs.h>

#include "si_ui.hpp"

namespace
{
    uint8_t partition_type(uint8_t fs_type)
    {
        switch (fs_type) {
        case FS_FAT12:
            return ESP_EXT_PART_TYPE_FAT12;
        case FS_FAT16:
            return ESP_EXT_PART_TYPE_FAT16;
        default:
            return ESP_EXT_PART_TYPE_FAT32;
        }
    }

    void show(si_ui *ui, int8_t percent)
    {
        if (ui != nullptr) {
            ui->display_card_setup(percent);
        }
    }
} // namespace

void storage_media::run_requested_format(si_ui *ui)
{
    card_id requested = {};
    size_t len = sizeof(requested);
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) {
        return;
    }
    const esp_err_t found = nvs_get_blob(nvs, KEY_FORMAT_REQUEST, &requested, &len);
    if (found == ESP_OK) {
        // Used up now, whatever happens next: a card that resets the probe
        // during a format must not be formatted again at every boot
        nvs_erase_key(nvs, KEY_FORMAT_REQUEST);
        nvs_commit(nvs);
    }
    nvs_close(nvs);
    if (found != ESP_OK) {
        return;
    }

    card_id present = {};
    read_card_id(card, present);
    if (!card_identified || len != sizeof(requested) || memcmp(&requested, &present, sizeof(present)) != 0) {
        ESP_LOGW(TAG, "format: the card asked for isn't in: nothing formatted");
        save_format_record(si_manage_FormatResult_FORMAT_CARD_CHANGED, ESP_OK);
        return;
    }

    // Stays as the result if the probe restarts before the format ends
    save_format_record(si_manage_FormatResult_FORMAT_INTERRUPTED, ESP_OK);
    const esp_err_t ret = format_card(ui);
    if (ret == ESP_OK) {
        ESP_LOGW(TAG, "format: the SD card is set up");
        save_format_record(si_manage_FormatResult_FORMAT_DONE, ESP_OK);
    } else {
        ESP_LOGE(TAG, "format: failed: 0x%x %s", ret, esp_err_to_name(ret));
        save_format_record(si_manage_FormatResult_FORMAT_FAILED, ret);
    }
}

esp_err_t storage_media::format_card(si_ui *ui)
{
    layout l = {};
    if (card.csd.sector_size != SECTOR_SIZE || !compute_layout(l)) {
        return ESP_ERR_INVALID_SIZE;
    }
    ESP_LOGW(
        TAG, "format: SD card %s: jobs %llu MiB, log %llu MiB", card.cid.name, (unsigned long long)(l.jobs_count * SECTOR_SIZE / (1024 * 1024)),
        (unsigned long long)(l.log_count * SECTOR_SIZE / (1024 * 1024))
    );
    show(ui, 0);

    whole_card.init(&card, card_lock, &card_away, 0, static_cast<uint64_t>(card.csd.capacity));
    jobs_volume.init(&card, card_lock, &card_away, l.jobs_first, l.jobs_count - JOURNAL_RESERVE / SECTOR_SIZE);
    log_volume.init(&card, card_lock, &card_away, l.log_first, l.log_count);

    // Allocated for the format only, and shared by its steps
    auto *work = static_cast<uint8_t *>(heap_caps_calloc(1, MKFS_WORK_SIZE, MALLOC_CAP_DEFAULT));
    auto *fs = static_cast<FATFS *>(heap_caps_calloc(1, sizeof(FATFS), MALLOC_CAP_DEFAULT));
    esp_err_t ret = work != nullptr && fs != nullptr ? format_volumes(ui, l, work, fs) : ESP_ERR_NO_MEM;
    heap_caps_free(work);
    heap_caps_free(fs);
    if (ret != ESP_OK) {
        return ret;
    }

    // Last: the marker makes it this probe's card
    ret = mount_card();
    if (ret != ESP_OK) {
        return ret;
    }
    ret = write_marker();
    unmount_card();
    show(ui, 100);
    return ret;
}

esp_err_t storage_media::format_volumes(si_ui *ui, const layout &l, uint8_t *work, FATFS *fs)
{
    // The partition table goes first: a format cut short then leaves a card
    // that plainly isn't set up, rather than one that looks it. work is zeroed.
    esp_err_t ret = whole_card.handle()->ops->write(whole_card.handle(), work, 0, SECTOR_SIZE);
    if (ret != ESP_OK) {
        return ret;
    }
    show(ui, 10);

    uint8_t jobs_fs = 0, log_fs = 0;
    ret = make_volume(jobs_volume, "SI JOBS", JOBS_CLUSTER, work, fs, &jobs_fs);
    if (ret != ESP_OK) {
        return ret;
    }
    show(ui, 60);
    ret = make_volume(log_volume, "SI LOG", LOG_CLUSTER, work, fs, &log_fs);
    if (ret != ESP_OK) {
        return ret;
    }
    show(ui, 80);

    ret = write_partition_table(l, jobs_fs, log_fs);
    show(ui, 90);
    return ret;
}

esp_err_t storage_media::make_volume(sd_region &region, const char *label, uint32_t cluster_size, uint8_t *work, FATFS *fs, uint8_t *fs_type_out)
{
    BYTE pdrv = 0xff;
    esp_err_t ret = ff_diskio_get_drive(&pdrv);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = ff_diskio_register_bdl(pdrv, region.handle());
    if (ret != ESP_OK) {
        return ret;
    }

    // FAT12/16/32 by size; no partition table inside the partition (FM_SFD)
    const char drive[3] = {static_cast<char>('0' + pdrv), ':', '\0'};
    const MKFS_PARM opt = {
        .fmt = FM_ANY | FM_SFD,
        .n_fat = 2,
        .align = 0,
        .n_root = 0,
        .au_size = cluster_size,
    };
    FRESULT fr = f_mkfs(drive, &opt, work, MKFS_WORK_SIZE);

    memset(fs, 0, sizeof(FATFS));
    fr = fr != FR_OK ? fr : f_mount(fs, drive, 1);
#if FF_USE_LABEL
    // What a computer shows for the volume; CONFIG_FATFS_USE_LABEL
    char labelled[16] = {};
    snprintf(labelled, sizeof(labelled), "%s%s", drive, label);
    fr = fr != FR_OK ? fr : f_setlabel(labelled);
#endif
    if (fr == FR_OK) {
        *fs_type_out = fs->fs_type;
        ESP_LOGI(
            TAG, "format: %s is FAT%s, %lu-byte clusters", label,
            fs->fs_type == FS_FAT32   ? "32"
            : fs->fs_type == FS_FAT16 ? "16"
                                      : "12",
            (unsigned long)(fs->csize * SECTOR_SIZE)
        );
    }
    f_mount(nullptr, drive, 0);
    ff_diskio_unregister(pdrv);
    ff_diskio_clear_pdrv_bdl(region.handle());

    if (fr != FR_OK) {
        ESP_LOGE(TAG, "format: %s: FatFS error %d", label, fr);
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t storage_media::write_partition_table(const layout &l, uint8_t jobs_fs_type, uint8_t log_fs_type)
{
    esp_ext_part_list_t list = {};
    list.sector_size = ESP_EXT_PART_SECTOR_SIZE_512B;

    // Inserted in order: slot 1 jobs, slot 2 log
    esp_ext_part_list_item_t item = {};
    item.info.address = l.jobs_first * SECTOR_SIZE;
    item.info.size = l.jobs_count * SECTOR_SIZE;
    item.info.type = partition_type(jobs_fs_type);
    esp_err_t ret = esp_ext_part_list_insert(&list, &item);

    item.info.address = l.log_first * SECTOR_SIZE;
    item.info.size = l.log_count * SECTOR_SIZE;
    item.info.type = partition_type(log_fs_type);
    ret = ret ?: esp_ext_part_list_insert(&list, &item);

    // The addresses are already 4 MiB aligned; KEEP_ADDRESS writes them as given
    esp_mbr_generate_extra_args_t args = {};
    args.sector_size = ESP_EXT_PART_SECTOR_SIZE_512B;
    args.align_policy = ESP_EXT_PART_ALIGN_POLICY_KEEP_ADDRESS;
    ret = ret ?: esp_mbr_bdl_write(whole_card.handle(), &list, &args);
    esp_ext_part_list_deinit(&list);
    return ret;
}

void storage_media::save_format_record(uint8_t result, esp_err_t error)
{
    last_format.result = result;
    last_format.error = error;
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) {
        return;
    }
    nvs_set_blob(nvs, KEY_FORMAT_RESULT, &last_format, sizeof(last_format));
    nvs_commit(nvs);
    nvs_close(nvs);
}
