#pragma once

#include <atomic>
#include <cstdint>

#include <esp_blockdev.h>
#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <sdmmc_cmd.h>

/**
 * A run of SD card sectors as an esp_blockdev: the whole card for the
 * partition table, or one partition for FatFS.
 *
 * Addresses are bytes from the start of the region and must be whole
 * sectors. Every region of a card shares the card's mutex, so the two FAT
 * volumes never interleave their commands on the bus.
 *
 * While the card is away (lost, see storage_media) reads and writes are
 * refused without a command: another card may be selected in its place, and
 * data commands don't name the card.
 *
 * The object is static storage; release() does nothing.
 */
class sd_region
{
public:
    /** @p lock is the card's mutex, shared by all its regions; @p away is read under it. */
    void init(sdmmc_card_t *card, SemaphoreHandle_t lock, const bool *away, uint64_t first_sector, uint64_t sector_count);

    esp_blockdev_handle_t handle()
    {
        return &dev;
    }

    uint64_t first_sector() const
    {
        return first;
    }

    uint64_t sector_count() const
    {
        return count;
    }

    /** Whether a write to the region has failed, or was refused, since init(). */
    bool write_failed() const
    {
        return failed_write.load();
    }

private:
    static esp_err_t read(esp_blockdev_handle_t handle, uint8_t *dst, size_t dst_size, uint64_t addr, size_t len);
    static esp_err_t write(esp_blockdev_handle_t handle, const uint8_t *src, uint64_t addr, size_t len);
    static esp_err_t erase(esp_blockdev_handle_t handle, uint64_t addr, size_t len);
    static esp_err_t sync(esp_blockdev_handle_t handle);
    static esp_err_t ioctl(esp_blockdev_handle_t handle, const uint8_t cmd, void *args);
    static esp_err_t release(esp_blockdev_handle_t handle);

    /** The card sectors of [addr, addr + len), or false when they aren't whole sectors inside the region. */
    bool to_sectors(uint64_t addr, size_t len, size_t *start_out, size_t *count_out) const;

    static const esp_blockdev_ops_t ops;

    esp_blockdev_t dev = {};
    sdmmc_card_t *card = nullptr;
    SemaphoreHandle_t lock = nullptr;
    const bool *away = nullptr;
    uint64_t first = 0;
    uint64_t count = 0;
    std::atomic<bool> failed_write = false;
};
