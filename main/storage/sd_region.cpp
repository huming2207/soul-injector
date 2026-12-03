#include "sd_region.hpp"

#include <cstring>

const esp_blockdev_ops_t sd_region::ops = {
    .read = sd_region::read,
    .write = sd_region::write,
    .erase = sd_region::erase,
    .sync = sd_region::sync,
    .ioctl = sd_region::ioctl,
    .release = sd_region::release,
};

void sd_region::init(sdmmc_card_t *_card, SemaphoreHandle_t _lock, const bool *_away, uint64_t first_sector, uint64_t sector_count)
{
    card = _card;
    lock = _lock;
    away = _away;
    first = first_sector;
    count = sector_count;
    failed_write.store(false);

    const size_t sector_size = card->csd.sector_size;
    memset(&dev, 0, sizeof(dev));
    dev.ctx = this;
    // SD cards rewrite sectors in place: no erase before a write
    dev.device_flags.read_only = 0;
    dev.device_flags.erase_before_write = 0;
    dev.device_flags.and_type_write = 0;
    dev.device_flags.default_val_after_erase = card->scr.erase_mem_state;
    dev.geometry.disk_size = sector_count * sector_size;
    dev.geometry.read_size = sector_size;
    dev.geometry.write_size = sector_size;
    dev.geometry.erase_size = sector_size;
    dev.geometry.recommended_read_size = sector_size;
    dev.geometry.recommended_write_size = sector_size;
    dev.ops = &ops;
}

bool sd_region::to_sectors(uint64_t addr, size_t len, size_t *start_out, size_t *count_out) const
{
    const uint64_t sector_size = card->csd.sector_size;
    if (addr % sector_size != 0 || len % sector_size != 0 || len == 0) {
        return false;
    }
    const uint64_t start = addr / sector_size;
    const uint64_t n = len / sector_size;
    if (start >= count || n > count - start) {
        return false;
    }
    // sdmmc_read_sectors() takes size_t sector numbers: 32 bits here, so cards up to 2 TiB
    const uint64_t card_start = first + start;
    if (card_start > SIZE_MAX || n > SIZE_MAX - card_start) {
        return false;
    }
    *start_out = static_cast<size_t>(card_start);
    *count_out = static_cast<size_t>(n);
    return true;
}

esp_err_t sd_region::read(esp_blockdev_handle_t handle, uint8_t *dst, size_t dst_size, uint64_t addr, size_t len)
{
    auto *self = static_cast<sd_region *>(handle->ctx);
    size_t start = 0, n = 0;
    if (dst == nullptr || dst_size < len || !self->to_sectors(addr, len, &start, &n)) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(self->lock, portMAX_DELAY);
    const esp_err_t ret = *self->away ? ESP_ERR_INVALID_STATE : sdmmc_read_sectors(self->card, dst, start, n);
    xSemaphoreGive(self->lock);
    return ret;
}

esp_err_t sd_region::write(esp_blockdev_handle_t handle, const uint8_t *src, uint64_t addr, size_t len)
{
    auto *self = static_cast<sd_region *>(handle->ctx);
    size_t start = 0, n = 0;
    if (src == nullptr || !self->to_sectors(addr, len, &start, &n)) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(self->lock, portMAX_DELAY);
    const esp_err_t ret = *self->away ? ESP_ERR_INVALID_STATE : sdmmc_write_sectors(self->card, src, start, n);
    xSemaphoreGive(self->lock);
    if (ret != ESP_OK) {
        self->failed_write.store(true);
    }
    return ret;
}

esp_err_t sd_region::erase(esp_blockdev_handle_t handle, uint64_t addr, size_t len)
{
    // Nothing asks for it: the flags say no erase is needed before a write
    (void)handle;
    (void)addr;
    (void)len;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t sd_region::sync(esp_blockdev_handle_t handle)
{
    // sdmmc_write_sectors() returns once the card has taken the data
    (void)handle;
    return ESP_OK;
}

esp_err_t sd_region::ioctl(esp_blockdev_handle_t handle, const uint8_t cmd, void *args)
{
    (void)handle;
    (void)cmd;
    (void)args;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t sd_region::release(esp_blockdev_handle_t handle)
{
    (void)handle;
    return ESP_OK;
}
