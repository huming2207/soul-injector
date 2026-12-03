#include "fw_asset_manager.hpp"

#include <cstdio>
#include <cstring>
#include <unistd.h>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <nvs.h>

#include "asset_store.hpp"
#include "config/job_decoder.hpp"

static_assert(fw_asset_manager::SHA256_LEN == asset_store::SHA256_LEN);

esp_err_t fw_asset_manager::verify_image(const char *what, const char *path, const uint8_t *pinned_sha256)
{
    uint8_t actual[asset_store::SHA256_LEN] = {};
    auto ret = asset_store::hash_file(path, actual);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "verify: cannot read the %s %s", what, path);
        return ret;
    }
    if (memcmp(actual, pinned_sha256, sizeof(actual)) != 0) {
        // The first 8 bytes of each are enough to tell which push it was.
        ESP_LOGE(TAG,
                 "verify: the %s %s isn't the one the job pins (SHA-256 %02x%02x%02x%02x%02x%02x%02x%02x..., the job "
                 "wants %02x%02x%02x%02x%02x%02x%02x%02x...): pushed again since the job was made?",
                 what, path, actual[0], actual[1], actual[2], actual[3], actual[4], actual[5], actual[6], actual[7],
                 pinned_sha256[0], pinned_sha256[1], pinned_sha256[2], pinned_sha256[3], pinned_sha256[4], pinned_sha256[5],
                 pinned_sha256[6], pinned_sha256[7]);
        return ESP_ERR_INVALID_CRC;
    }
    return ESP_OK;
}

void fw_asset_manager::make_script_path(const si_job_Job &new_job, char *out, size_t len)
{
    out[0] = '\0';
    if (new_job.has_script) {
        snprintf(out, len, "%s/%s", asset_store::BASE_PATH, new_job.script.asset);
    }
}

esp_err_t fw_asset_manager::verify_job_images(const si_job_Job &new_job)
{
    if (new_job.has_script && new_job.script.sha256.size == SHA256_LEN) {
        char path[sizeof(script_file)];
        make_script_path(new_job, path, sizeof(path));
        auto ret = verify_image("script", path, new_job.script.sha256.bytes);
        if (ret != ESP_OK) {
            return ret;
        }
    }

    if (new_job.target.has_cortex_m) {
        return verify_image("firmware", FIRMWARE_PATH, new_job.target.cortex_m.firmware_sha256);
    }

    const si_job_Esp32 &esp32 = new_job.target.esp32;
    for (pb_size_t i = 0; i < esp32.images_count; i++) {
        auto ret = verify_image("image", esp32.images[i].path, esp32.images[i].sha256);
        if (ret != ESP_OK) {
            return ret;
        }
    }
    return ESP_OK;
}

esp_err_t fw_asset_manager::verify_images() const
{
    if (job == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    return verify_job_images(*job);
}

esp_err_t fw_asset_manager::decode(const char *path, decoded_job &out)
{
    out.job = static_cast<si_job_Job *>(heap_caps_calloc(1, sizeof(si_job_Job), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (out.job == nullptr) {
        ESP_LOGE(TAG, "decode: cannot allocate %zu bytes for the job", sizeof(si_job_Job));
        return ESP_ERR_NO_MEM;
    }

    auto ret = si::config::decode_job(path, *out.job, &out.algo_bin, &out.algo_bin_len);
    ret = ret ?: verify_job_images(*out.job);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "decode: failed to load %s: 0x%x %s", path, ret, esp_err_to_name(ret));
        heap_caps_free(out.algo_bin);
        heap_caps_free(out.job);
        out = {};
    }
    return ret;
}

void fw_asset_manager::publish(const decoded_job &decoded, const uint8_t *sha256)
{
    heap_caps_free(algo_bin_storage);
    heap_caps_free(job);
    algo_bin_storage = decoded.algo_bin;
    job = decoded.job;
    memcpy(active_sha256, sha256, sizeof(active_sha256));
    si::config::fill_target_config(*job, algo_bin_storage, decoded.algo_bin_len, cfg);
    make_script_path(*job, script_file, sizeof(script_file));
    ESP_LOGI(TAG, "publish: '%s' active, algo_bin=%zu bytes", job_name(), cfg.algo.algo_bin_len);
}

bool fw_asset_manager::load_assigned(uint8_t *sha256_out)
{
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        return false;
    }
    size_t len = SHA256_LEN;
    const bool found = nvs_get_blob(nvs, KEY_ASSIGNED, sha256_out, &len) == ESP_OK && len == SHA256_LEN;
    nvs_close(nvs);
    return found;
}

esp_err_t fw_asset_manager::save_assigned(const uint8_t *sha256)
{
    uint8_t stored[SHA256_LEN] = {};
    if (load_assigned(stored) && memcmp(stored, sha256, SHA256_LEN) == 0) {
        return ESP_OK;
    }
    nvs_handle_t nvs;
    esp_err_t ret = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = nvs_set_blob(nvs, KEY_ASSIGNED, sha256, SHA256_LEN);
    ret = ret ?: nvs_commit(nvs);
    nvs_close(nvs);
    return ret;
}

esp_err_t fw_asset_manager::init()
{
    uint8_t assigned[SHA256_LEN] = {};
    const bool has_assigned = load_assigned(assigned);

    uint8_t sha256[asset_store::SHA256_LEN] = {};
    auto ret = asset_store::hash_file(JOB_PATH, sha256);
    if (ret == ESP_ERR_NOT_FOUND) {
        problem = has_assigned ? load_problem::missing : load_problem::none;
        ESP_LOGW(TAG, "init: no job stored%s, waiting for one over SIDP", has_assigned ? " (one was sent to this probe)" : "");
        return ret;
    }

    // The job file comes with the storage: an SD card may hold another
    // probe's job, or an old one of this probe's. Only the job last sent to
    // this probe runs.
    if (ret == ESP_OK && has_assigned && memcmp(assigned, sha256, SHA256_LEN) != 0) {
        ESP_LOGE(TAG, "init: the stored job isn't the one last sent to this probe");
        problem = load_problem::not_assigned;
        return ESP_ERR_INVALID_STATE;
    }

    decoded_job decoded = {};
    ret = ret ?: decode(JOB_PATH, decoded);
    if (ret == ESP_OK) {
        // A probe updated from a firmware that kept no record: the stored job is its job
        if (!has_assigned) {
            save_assigned(sha256);
        }
        publish(decoded, sha256);
    }
    return ret;
}

esp_err_t fw_asset_manager::activate_staged(const uint8_t *sha256)
{
    // A published job is always the one saved in JOB_PATH: nothing to install.
    // Its images may have been replaced since, though: check them as an
    // activation would, and drop the staged copy of the same job.
    if (job != nullptr && memcmp(active_sha256, sha256, sizeof(active_sha256)) == 0) {
        unlink(STAGED_JOB_PATH);
        return verify_images();
    }

    uint8_t staged[asset_store::SHA256_LEN] = {};
    if (asset_store::hash_file(STAGED_JOB_PATH, staged) != ESP_OK || memcmp(staged, sha256, sizeof(staged)) != 0) {
        ESP_LOGE(TAG, "activate_staged: no staged job with the requested hash");
        return ESP_ERR_NOT_FOUND;
    }

    decoded_job decoded = {};
    auto ret = decode(STAGED_JOB_PATH, decoded);
    if (ret != ESP_OK) {
        return ret;
    }

    // The record first: a reset before the file is in place leaves the old
    // job refused, never run in place of the new one
    ret = save_assigned(sha256);
    // Save before publishing: a failure keeps the previous job running until reboot
    ret = ret ?: asset_store::install_file(STAGED_JOB_PATH, JOB_PATH);
    if (ret != ESP_OK) {
        heap_caps_free(decoded.algo_bin);
        heap_caps_free(decoded.job);
        return ret;
    }

    publish(decoded, sha256);
    problem = load_problem::none;
    return ESP_OK;
}

const char *fw_asset_manager::job_name() const
{
    if (job == nullptr) {
        return "";
    }
    return job->name[0] != '\0' ? job->name : job->target.variant_name;
}

const si_job_Procedure *fw_asset_manager::non_empty(bool present, const si_job_Procedure &procedure)
{
    if (!present || procedure.steps_count == 0) {
        return nullptr;
    }
    return &procedure;
}

const si_job_Procedure *fw_asset_manager::pre_program_steps() const
{
    if (job == nullptr) {
        return nullptr;
    }
    return non_empty(job->has_pre_program, job->pre_program);
}

const si_job_Procedure *fw_asset_manager::post_program_steps() const
{
    if (job == nullptr) {
        return nullptr;
    }
    return non_empty(job->has_post_program, job->post_program);
}

const char *fw_asset_manager::script_path() const
{
    return job != nullptr && script_file[0] != '\0' ? script_file : nullptr;
}

const uint8_t *fw_asset_manager::script_sha256() const
{
    if (script_path() == nullptr || job->script.sha256.size != SHA256_LEN) {
        return nullptr;
    }
    return job->script.sha256.bytes;
}

uint32_t fw_asset_manager::hook_timeout_ms() const
{
    return script_path() != nullptr ? job->script.hook_timeout_ms : 0;
}

si_job_RunEnd fw_asset_manager::run_end(bool passed) const
{
    si_job_RunEnd end = si_job_RunEnd_RUN_END_DEFAULT;
    if (job != nullptr) {
        end = passed ? job->on_pass : job->on_fail;
    }
    if (end == si_job_RunEnd_RUN_END_DEFAULT) {
        // A passed run boots the new firmware; a failed one is left for a look.
        end = passed ? si_job_RunEnd_RUN_END_RESET : si_job_RunEnd_RUN_END_AS_IS;
    }
    return end;
}

bool fw_asset_manager::script_network() const
{
    return script_path() != nullptr && job->script.network;
}
