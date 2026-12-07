#ifndef _HAKO_PDU_DATA_HPP_
#define _HAKO_PDU_DATA_HPP_

#include "data/hako_base_data.hpp"
#include "utils/hako_share/hako_shared_memory_factory.hpp"
#include "utils/hako_config_loader.hpp"
#include "utils/hako_share/impl/hako_flock.hpp"
#include <string.h>
#include <iostream>
#include "hako_log.hpp"
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

// Bytes of a PDU packet that are in use: its MetaData total_size when the packet
// starts with valid MetaData (magic 0x12345678, version 1) and fits in len; else len.
static inline size_t hako_pdu_packet_used_size(const char *packet, size_t len)
{
    if (packet == nullptr || len < 24) {
        return len;
    }
    uint32_t magic = 0, version = 0, total = 0;
    memcpy(&magic, packet, sizeof(magic));
    memcpy(&version, packet + 4, sizeof(version));
    memcpy(&total, packet + 16, sizeof(total));
    if (magic != 0x12345678U || version != 1U || total < 24U || total > len) {
        return len;
    }
    return static_cast<size_t>(total);
}
#include <algorithm>
#include <limits>
#ifdef HAKO_CORE_EXTENSION
#include "hako_extension.hpp"
#endif

namespace hako::data {
    namespace {
        static inline std::string get_pdu_init_lock_filepath()
        {
            char buf[4096];
            HakoConfigType config;
            hako_config_load(config);

            if (config.param == nullptr) {
                snprintf(buf, sizeof(buf), "./pdu_init.lock");
            }
            else {
                std::string core_mmap_path = config.param["core_mmap_path"];
                snprintf(buf, sizeof(buf), "%s/pdu_init.lock", core_mmap_path.c_str());
            }
            return std::string(buf);
        }
        static inline HakoFlockObjectType* acquire_pdu_init_lock()
        {
            std::string filepath = get_pdu_init_lock_filepath();
            HakoFlockObjectType* lock = hako_flock_create(filepath);
            if (lock == nullptr) {
                std::cout << "ERROR: failed to create pdu init lock file: " << filepath << std::endl;
                return nullptr;
            }
            hako_flock_acquire(lock);
            return lock;
        }
        static inline void release_pdu_init_lock(HakoFlockObjectType* lock)
        {
            if (lock == nullptr) {
                return;
            }
            hako_flock_release(lock);
            hako_flock_destroy(lock);
        }
    }
    class HakoPduData {
    public:
        HakoPduData(HakoPduMetaDataType *pdu_meta_data, std::shared_ptr<hako::utils::HakoSharedMemory> master_shmp, const std::string& shm_type)
        {
            this->pdu_meta_data_ = pdu_meta_data;
            this->pdu_ = nullptr;
            this->master_shmp_ = master_shmp;
            this->asset_shmp_ = hako::utils::hako_shared_memory_create(shm_type);
            this->rebuild_pdu_channel_index();
        }
        virtual ~HakoPduData()
        {
            this->pdu_meta_data_ = nullptr;
            this->pdu_ = nullptr;
        }
        bool create_channel(HakoPduChannelIdType channel_id, size_t size)
        {
            bool ret = false;
            if (channel_id >= HAKO_PDU_CHANNEL_MAX) {
                return false;
            }
            this->lock_channel_table();
            if (this->pdu_meta_data_->channel[channel_id].size == 0) {
                this->pdu_meta_data_->channel[channel_id].size = size;
                std::cout << "create_channel: id=" << channel_id << " size=" << size << std::endl;
                this->pdu_meta_data_->channel_num++;
                ret = true;
            }
            this->unlock_channel_table();
            HAKO_LOG_INFO("channel_id = %d size = %d ret = %d", channel_id, size, ret);
            return ret;
        }
        bool is_exist_lchannel(const std::string& robo_name, HakoPduChannelIdType channel_id)
        {
            return (this->get_pdu_channel(robo_name, channel_id) >= 0);
        }
        bool create_lchannel(const std::string& robo_name, HakoPduChannelIdType channel_id, size_t size)
        {
            bool ret = true;
            if (robo_name.length() >= HAKO_FIXED_STRLEN_MAX) {
                printf("ERROR: robo_name length(%ld) is over max(%d)\n", robo_name.length(), HAKO_FIXED_STRLEN_MAX);
                HAKO_LOG_ERROR("ERROR: robo_name length(%ld) is over max(%d)\n", robo_name.length(), HAKO_FIXED_STRLEN_MAX);
                return false;
            }
            this->lock_channel_table();
            if (this->is_exist_lchannel(robo_name, channel_id)) {
                this->unlock_channel_table();
                HAKO_LOG_INFO("INFO: already exist channel: %s %d\n", robo_name.c_str(), channel_id);
                return true;
            }
            auto new_channel_id = this->pdu_meta_data_->channel_num;
            if (new_channel_id >= HAKO_PDU_CHANNEL_MAX) {
                printf("ERROR: pdu chanel is full\n");
                HAKO_LOG_ERROR("ERROR: pdu chanel is full\n");
                ret = false;
            }
            else if (this->pdu_meta_data_->channel[new_channel_id].size == 0) {
                hako::utils::hako_string2fixed(robo_name, this->pdu_meta_data_->channel_map[new_channel_id].robo_name);
                this->pdu_meta_data_->channel_map[new_channel_id].logical_channel_id = channel_id;
                this->pdu_meta_data_->channel[new_channel_id].size = size;
                std::cout << "INFO: " << robo_name << " create_lchannel: logical_id=" << channel_id << " real_id=" << new_channel_id << " size=" << size << std::endl;
                {
                    std::unique_lock<std::shared_mutex> lock(this->pdu_channel_cache_mutex_);
                    this->pdu_channel_cache_.emplace(PduChannelKey{robo_name, channel_id}, new_channel_id);
                }
                this->pdu_meta_data_->channel_num++;
                ret = true;
            }
            this->unlock_channel_table();
            HAKO_LOG_INFO("robo_name = %s channel_id = %d size = %d ret = %d", robo_name.c_str(), channel_id, size, ret);
            return ret;
        }
        void lock_channel_table()
        {
            if (this->pdu_meta_data_ == nullptr) {
                return;
            }
            hako_spin_lock_bool(&this->pdu_meta_data_->atomic_is_channel_table_busy);
        }
        void unlock_channel_table()
        {
            if (this->pdu_meta_data_ == nullptr) {
                return;
            }
            hako_spin_unlock_bool(&this->pdu_meta_data_->atomic_is_channel_table_busy);
        }
        HakoPduChannelIdType get_pdu_channel(const std::string& robo_name, HakoPduChannelIdType channel_id)
        {
            {
                std::shared_lock<std::shared_mutex> lock(this->pdu_channel_cache_mutex_);
                auto it = this->pdu_channel_cache_.find(PduChannelKey{robo_name, channel_id});
                if (it != this->pdu_channel_cache_.end()) {
                    return it->second;
                }
            }
            for (int i = 0; i < this->pdu_meta_data_->channel_num; i++) {
                HakoPduChannelMapType &entry = this->pdu_meta_data_->channel_map[i];
                if (entry.logical_channel_id != channel_id) {
                    continue;
                }
                else if (entry.robo_name.len != robo_name.length()) {
                    continue;
                }
                else if (strncmp(entry.robo_name.data, robo_name.c_str(), entry.robo_name.len) != 0) {
                    continue;
                }
                {
                    std::unique_lock<std::shared_mutex> lock(this->pdu_channel_cache_mutex_);
                    this->pdu_channel_cache_.emplace(PduChannelKey{robo_name, channel_id}, i);
                }
                return i;
            }
            return -1;
        }
        void rebuild_pdu_channel_index()
        {
            std::unique_lock<std::shared_mutex> lock(this->pdu_channel_cache_mutex_);
            this->pdu_channel_cache_.clear();
            if (this->pdu_meta_data_ == nullptr) {
                return;
            }
            for (int i = 0; i < this->pdu_meta_data_->channel_num; i++) {
                HakoPduChannelMapType& entry = this->pdu_meta_data_->channel_map[i];
                if (entry.robo_name.len <= 0) {
                    continue;
                }
                this->pdu_channel_cache_.emplace(
                    PduChannelKey{
                        std::string(entry.robo_name.data, entry.robo_name.len),
                        entry.logical_channel_id
                    },
                    i
                );
            }
        }
        bool is_pdu_dirty(HakoAssetIdType asset_id, HakoPduChannelIdType channel_id)
        {
            uint32_t read_ver = hako_atomic_load_u32(&this->pdu_meta_data_->atomic_pdu_read_version[asset_id][channel_id]);
            uint32_t write_ver = hako_atomic_load_u32(&this->pdu_meta_data_->atomic_pdu_write_version[channel_id]);
            return read_ver != write_ver;
        }

        bool is_pdu_wbusy(HakoPduChannelIdType channel_id)
        {
            return hako_atomic_load_bool(&this->pdu_meta_data_->atomic_is_wbusy[channel_id]);
        }
        bool is_pdu_rbusy(HakoPduChannelIdType channel_id)
        {
            bool ret = false;
            if (hako_atomic_load_bool(&this->pdu_meta_data_->atomic_is_rbusy_for_external[channel_id])) {
                return true;
            }
            for (int i = 0; i < HAKO_DATA_MAX_ASSET_NUM; i++) {
                if (hako_atomic_load_bool(&this->pdu_meta_data_->atomic_is_rbusy[i][channel_id])) {
                    ret = true;
                    break;
                }
            }
            return ret;
        }
        void set_pdu_wbusy_status(HakoPduChannelIdType channel_id, bool busy_status)
        {
            hako_atomic_store_bool(&this->pdu_meta_data_->atomic_is_wbusy[channel_id], busy_status);
        }
        void set_pdu_rbusy_status(HakoAssetIdType asset_id, HakoPduChannelIdType channel_id, bool busy_status)
        {
            hako_atomic_store_bool(&this->pdu_meta_data_->atomic_is_rbusy[asset_id][channel_id], busy_status);
        }
        void set_pdu_rbusy_status_for_external(HakoPduChannelIdType channel_id, bool busy_status)
        {
            hako_atomic_store_bool(&this->pdu_meta_data_->atomic_is_rbusy_for_external[channel_id], busy_status);
        }
        /*
         * writers: only one!
         */
#ifdef HAKO_CORE_EXTENSION
        bool write_pdu_spin_lock(HakoPduChannelIdType channel_id)
        {
            this->set_pdu_wbusy_status(channel_id, true);
            int spins = 0;
            while (this->is_pdu_rbusy(channel_id)) {
                //usleep(1000); /* 1msec sleep */
                hako_cpu_relax_backoff(spins);
            }
            return true;
        }
        bool write_pdu_spin_unlock(HakoPduChannelIdType channel_id)
        {
            this->set_pdu_wbusy_status(channel_id, false);
            return true;
        }
#endif
        bool write_pdu(HakoPduChannelIdType channel_id, const char *pdu_data, size_t len)
        {
            //printf("write_pdu: channel_id=%d len=%zu size=%zu\n", channel_id, len, this->pdu_meta_data_->channel[channel_id].size);
            if (channel_id >= HAKO_PDU_CHANNEL_MAX) {
                HAKO_LOG_ERROR("channel_id >= MAX(%d) channel_id = %d len = %d", HAKO_PDU_CHANNEL_MAX, channel_id, len);
                return false;
            }
            else if (len > this->pdu_meta_data_->channel[channel_id].size) {
                HAKO_LOG_ERROR("len > channel_size(%d) channel_id = %d len = %d", this->pdu_meta_data_->channel[channel_id].size, channel_id, len);
                return false;
            }
            else if (this->pdu_ == nullptr) {
#ifdef FIX_PDU_CREATE_TIMING
                HAKO_LOG_ERROR("PDU is not created yet");
                return false;
#else
                this->load();
#endif
            }
            this->set_pdu_wbusy_status(channel_id, true);
            int spins = 0;
            while (this->is_pdu_rbusy(channel_id)) {
                //usleep(1000); /* 1msec sleep */
                hako_cpu_relax_backoff(spins);
            }
#ifdef HAKO_CORE_EXTENSION
            if (this->asset_extension_ != nullptr) {
                if (this->asset_extension_->on_pdu_data_before_write(channel_id) == false) {
                    this->set_pdu_wbusy_status(channel_id, false);
                    return false;    
                }
            }
#endif
            uint64_t off64 = this->pdu_meta_data_->channel[channel_id].offset;
            if (off64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
                return false;
            }
            size_t off = static_cast<size_t>(off64);
            memcpy(&this->pdu_[off], &pdu_data[0], len);
            hako_atomic_store_bool(&this->pdu_meta_data_->atomic_is_dirty[channel_id], true);
            hako_atomic_fetch_add_u32(&this->pdu_meta_data_->atomic_pdu_write_version[channel_id], 1);

#ifdef HAKO_CORE_EXTENSION
            if (this->asset_extension_ != nullptr) {
                this->asset_extension_->on_pdu_data_write(channel_id);
            }
#endif
            this->set_pdu_wbusy_status(channel_id, false);
            return true;
        }

        /*
         * readers: only one!
         */
#ifdef HAKO_CORE_EXTENSION
        bool read_pdu_spin_lock(HakoAssetIdType asset_id, HakoPduChannelIdType channel_id)
        {
            if (asset_id >= 0) {
                return this->read_pdu_for_asset_spin_lock(asset_id, channel_id);
            }
            else {
                return this->read_pdu_for_external_spin_lock(channel_id);
            }
        }
        bool read_pdu_spin_unlock(HakoAssetIdType asset_id, HakoPduChannelIdType channel_id)
        {
            if (asset_id >= 0) {
                return this->read_pdu_for_asset_spin_unlock(asset_id, channel_id);
            }
            else {
                return this->read_pdu_for_external_spin_unlock(channel_id);
            }
        }

        bool read_pdu_for_asset_spin_lock(HakoAssetIdType asset_id, HakoPduChannelIdType channel_id)
        {
            int spins = 0;
            while (true) {
                this->set_pdu_rbusy_status(asset_id, channel_id, true);
                if (this->is_pdu_wbusy(channel_id)) {
                    this->set_pdu_rbusy_status(asset_id, channel_id, false);
                    //usleep(1000); /* 1msec sleep */
                    hako_cpu_relax_backoff(spins);
                    continue;
                }
                break;
            }
            return true;
        }
        bool read_pdu_for_asset_spin_unlock(HakoAssetIdType asset_id, HakoPduChannelIdType channel_id)
        {
            this->set_pdu_rbusy_status(asset_id, channel_id, false);
            return true;
        }
        bool read_pdu_for_external_spin_lock(HakoPduChannelIdType channel_id)
        {
            int spins = 0;
            while (true) {
                this->set_pdu_rbusy_status_for_external(channel_id, true);
                if (this->is_pdu_wbusy(channel_id)) {
                    this->set_pdu_rbusy_status_for_external(channel_id, false);
                    //usleep(1000); /* 1msec sleep */
                    hako_cpu_relax_backoff(spins);
                    continue;
                }
                break;
            }            
            return true;
        }
        bool read_pdu_for_external_spin_unlock(HakoPduChannelIdType channel_id)
        {
            this->set_pdu_rbusy_status_for_external(channel_id, false);
            return true;
        }
#endif
        bool read_pdu(HakoAssetIdType asset_id, HakoPduChannelIdType channel_id, char *pdu_data, size_t len)
        {
            if (channel_id >= HAKO_PDU_CHANNEL_MAX) {
                HAKO_LOG_ERROR("channel_id >= MAX(%d) channel_id = %d len = %d", HAKO_PDU_CHANNEL_MAX, channel_id, len);
                return false;
            }
            else if (len > this->pdu_meta_data_->channel[channel_id].size) {
                HAKO_LOG_ERROR("len > channel_size(%d) channel_id = %d len = %d", this->pdu_meta_data_->channel[channel_id].size, channel_id, len);
                return false;
            }
            else if (this->pdu_ == nullptr) {
#ifdef FIX_PDU_CREATE_TIMING
                HAKO_LOG_ERROR("PDU is not created yet");
                return false;
#else
                this->load();
#endif
            }
            //READER wait until WRITER has done with rbusy flag=false 
            //in order to avoid deadlock situation for waiting each other...
            int spins = 0;
            while (true) {
                this->set_pdu_rbusy_status(asset_id, channel_id, true);
                if (this->is_pdu_wbusy(channel_id)) {
                    this->set_pdu_rbusy_status(asset_id, channel_id, false);
                    //usleep(1000); /* 1msec sleep */
                    hako_cpu_relax_backoff(spins);
                    continue;
                }
                break;
            }
            uint64_t off64 = this->pdu_meta_data_->channel[channel_id].offset;
            if (off64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
                return false;
            }
            size_t off = static_cast<size_t>(off64);
            memcpy(pdu_data, &this->pdu_[off], len);
            uint32_t write_ver = hako_atomic_load_u32(&this->pdu_meta_data_->atomic_pdu_write_version[channel_id]);
            hako_atomic_store_u32(&this->pdu_meta_data_->atomic_pdu_read_version[asset_id][channel_id], write_ver);
            this->set_pdu_rbusy_status(asset_id, channel_id, false);
            return true;
        }
        // read_pdu() that copies only the bytes in use (hako_pdu_packet_used_size of the channel).
        bool read_pdu_used(HakoAssetIdType asset_id, HakoPduChannelIdType channel_id, char *pdu_data, size_t len)
        {
            if (channel_id >= HAKO_PDU_CHANNEL_MAX) {
                HAKO_LOG_ERROR("channel_id >= MAX(%d) channel_id = %d len = %d", HAKO_PDU_CHANNEL_MAX, channel_id, len);
                return false;
            }
            else if (len > this->pdu_meta_data_->channel[channel_id].size) {
                HAKO_LOG_ERROR("len > channel_size(%d) channel_id = %d len = %d", this->pdu_meta_data_->channel[channel_id].size, channel_id, len);
                return false;
            }
            else if (this->pdu_ == nullptr) {
#ifdef FIX_PDU_CREATE_TIMING
                HAKO_LOG_ERROR("PDU is not created yet");
                return false;
#else
                this->load();
#endif
            }
            int spins = 0;
            while (true) {
                this->set_pdu_rbusy_status(asset_id, channel_id, true);
                if (this->is_pdu_wbusy(channel_id)) {
                    this->set_pdu_rbusy_status(asset_id, channel_id, false);
                    hako_cpu_relax_backoff(spins);
                    continue;
                }
                break;
            }
            uint64_t off64 = this->pdu_meta_data_->channel[channel_id].offset;
            if (off64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
                this->set_pdu_rbusy_status(asset_id, channel_id, false);
                return false;
            }
            size_t off = static_cast<size_t>(off64);
            memcpy(pdu_data, &this->pdu_[off], hako_pdu_packet_used_size(&this->pdu_[off], len));
            uint32_t write_ver = hako_atomic_load_u32(&this->pdu_meta_data_->atomic_pdu_write_version[channel_id]);
            hako_atomic_store_u32(&this->pdu_meta_data_->atomic_pdu_read_version[asset_id][channel_id], write_ver);
            this->set_pdu_rbusy_status(asset_id, channel_id, false);
            return true;
        }
        bool read_pdu_for_external(HakoPduChannelIdType channel_id, char *pdu_data, size_t len)
        {
            if (channel_id >= HAKO_PDU_CHANNEL_MAX) {
                HAKO_LOG_ERROR("channel_id >= MAX(%d) channel_id = %d len = %d", HAKO_PDU_CHANNEL_MAX, channel_id, len);
                return false;
            }
            else if (len > this->pdu_meta_data_->channel[channel_id].size) {
                HAKO_LOG_ERROR("len > channel_size(%d) channel_id = %d len = %d", this->pdu_meta_data_->channel[channel_id].size, channel_id, len);
                return false;
            }
            else if (this->pdu_ == nullptr) {
                this->load();
            }
            //READER wait until WRITER has done with rbusy flag=false 
            //in order to avoid deadlock situation for waiting each other...
            int spins = 0;
            while (true) {
                this->set_pdu_rbusy_status_for_external(channel_id, true);
                if (this->is_pdu_wbusy(channel_id)) {
                    this->set_pdu_rbusy_status_for_external(channel_id, false);
                    //usleep(1000); /* 1msec sleep */
                    hako_cpu_relax_backoff(spins);
                    continue;
                }
                break;
            }
            uint64_t off64 = this->pdu_meta_data_->channel[channel_id].offset;
            if (off64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
                return false;
            }
            size_t off = static_cast<size_t>(off64);
            memcpy(pdu_data, &this->pdu_[off], len);
            this->set_pdu_rbusy_status_for_external(channel_id, false);
            return true;
        }
        bool read_pdu_nolock(HakoPduChannelIdType channel_id, char *pdu_data, size_t len)
        {
            if (channel_id >= HAKO_PDU_CHANNEL_MAX) {
                return false;
            }
            else if (pdu_data == nullptr) {
                return false;
            }
            else if (this->pdu_ == nullptr) {
                this->load(false);
            }
            uint64_t ch_size64 = this->pdu_meta_data_->channel[channel_id].size;
            if (ch_size64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
                return false;
            }
            size_t ch_size = static_cast<size_t>(ch_size64);
            size_t copy_len = std::min(len, ch_size);
            uint64_t off64 = this->pdu_meta_data_->channel[channel_id].offset;
            if (off64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
                return false;
            }
            size_t off = static_cast<size_t>(off64);
            memcpy(pdu_data, &this->pdu_[off], copy_len);
            return true;
        }
        bool write_pdu_nolock(HakoPduChannelIdType channel_id, const char *pdu_data, size_t len)
        {
            if (channel_id >= HAKO_PDU_CHANNEL_MAX) {
                return false;
            }
            else if (pdu_data == nullptr) {
                return false;
            }
            else if (this->pdu_ == nullptr) {
                this->load(false);
            }
            uint64_t ch_size64 = this->pdu_meta_data_->channel[channel_id].size;
            if (ch_size64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
                return false;
            }
            size_t ch_size = static_cast<size_t>(ch_size64);
            size_t copy_len = std::min(len, ch_size);
            uint64_t off64 = this->pdu_meta_data_->channel[channel_id].offset;
            if (off64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
                return false;
            }
            size_t off = static_cast<size_t>(off64);
            memcpy(&this->pdu_[off], pdu_data, copy_len);
            return true;
        }
        size_t pdu_size_nolock(HakoPduChannelIdType channel_id)
        {
            if (channel_id >= HAKO_PDU_CHANNEL_MAX) {
                return -1;
            }
            uint64_t ch_size64 = this->pdu_meta_data_->channel[channel_id].size;
            if (ch_size64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
                return -1;
            }
            return static_cast<size_t>(ch_size64);
        }

        void notify_read_pdu_done(HakoAssetIdType asset_id)
        {
            if (asset_id >= HAKO_DATA_MAX_ASSET_NUM) {
                return;
            }
            /* NOP */
            return;
        }
        void notify_write_pdu_done(HakoAssetIdType asset_id)
        {
            if (asset_id >= HAKO_DATA_MAX_ASSET_NUM) {
                return;
            }
            if (this->pdu_meta_data_->mode == HakoTimeMode_Master) {
                return;
            }
            this->pdu_meta_data_->asset_pdu_check_status[asset_id] = true;
            int count = 0;
            for (int i = 0; i < HAKO_DATA_MAX_ASSET_NUM; i++) {

                if (this->pdu_meta_data_->asset_pdu_check_status[i] == true) {
                    count++;
                }
            }
            if (count >= this->pdu_meta_data_->asset_num) {
                this->pdu_meta_data_->mode = HakoTimeMode_Master;
            }
        }
        bool is_pdu_sync_mode(HakoAssetIdType asset_id)
        {
            if (asset_id >= HAKO_DATA_MAX_ASSET_NUM) {
                return false;
            }
            if (this->pdu_meta_data_->mode == HakoTimeMode_Master) {
                return false;
            }
            return !(this->pdu_meta_data_->asset_pdu_check_status[asset_id]);
        }
        bool is_simulation_mode()
        {
            if (this->pdu_meta_data_->mode == HakoTimeMode_Master) {
                return true;
            }
            return false;
        }
        /*
         * for master api
         */
        void create(uint32_t asset_num)
        {
            HakoFlockObjectType* init_lock = acquire_pdu_init_lock();
            if (init_lock == nullptr) {
                return;
            }
#ifdef FIX_PDU_CREATE_TIMING
            HAKO_LOG_INFO("PDU CREATE: asset_num = %d %p", asset_num, this->pdu_);
#else
            HAKO_LOG_INFO("PDU CREATE: asset_num = %d", asset_num);
            if (this->pdu_ != nullptr) {
                this->pdu_meta_data_->asset_num = asset_num;
                this->pdu_meta_data_->mode = HakoTimeMode_Asset;
                std::cout << "ALREADY CREATED PDU DATA" << std::endl;
                HAKO_LOG_INFO("ALREADY CREATED PDU DATA");
                release_pdu_init_lock(init_lock);
                return;
            }
#endif
            this->pdu_meta_data_->mode = HakoTimeMode_Asset;

            uint64_t total_size = this->pdu_total_size();
            if (total_size > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
                release_pdu_init_lock(init_lock);
                return;
            }
            size_t total_size_size_t = static_cast<size_t>(total_size);
            HAKO_LOG_INFO("START CREATE PDU DATA: total_size=%zu", total_size_size_t);
            std::cout << "START CREATE PDU DATA: total_size= " << total_size << std::endl;
            auto shmid = this->asset_shmp_->create_memory(HAKO_SHARED_MEMORY_ID_1, total_size_size_t);
            HAKO_ASSERT(shmid >= 0);
            (void)shmid;
            void *datap = this->asset_shmp_->lock_memory(HAKO_SHARED_MEMORY_ID_1);
            {
                uint64_t off = 0;
                this->pdu_meta_data_->asset_num = asset_num;
                for (int i = 0; i < HAKO_PDU_CHANNEL_MAX; i++) {
                    this->pdu_meta_data_->channel[i].offset = off;
                    off += this->pdu_meta_data_->channel[i].size;
                }
                memset(datap, 0, total_size_size_t);
            }
            this->asset_shmp_->unlock_memory(HAKO_SHARED_MEMORY_ID_1);
#ifdef HAKO_CORE_EXTENSION
            if (this->master_ext_ != nullptr) {
                this->master_ext_->on_pdu_data_create();
            }
#endif
            this->pdu_ = static_cast<char*>(datap);
            this->rebuild_pdu_channel_index();
            std::cout << "PDU DATA CREATED" << std::endl;
            printf("CREATED ADDR=%p\n", datap);
            HAKO_LOG_INFO("CREATED ADDR=%p", datap);
            release_pdu_init_lock(init_lock);
        }
        /*
         * for master api
         */
        void reset()
        {
            HakoFlockObjectType* init_lock = acquire_pdu_init_lock();
            if (init_lock == nullptr) {
                return;
            }
            if (this->pdu_ == nullptr) {
                std::cout << "PDU is not created yet" << std::endl;
                release_pdu_init_lock(init_lock);
                return;
            }
            HAKO_LOG_INFO("RESET EVENT OCCURED");
            std::cout << "EVENT: reset, so start clearing pdu data" << std::endl;
            (void)this->master_shmp_->lock_memory(HAKO_SHARED_MEMORY_ID_0);
            {
                //this->pdu_meta_data_->asset_num = 0;
                //this->pdu_meta_data_->channel_num = 0;
                this->pdu_meta_data_->pdu_sync_asset_id = 0;
                this->pdu_meta_data_->mode = HakoTimeMode_Asset;
                for (int i = 0; i < HAKO_DATA_MAX_ASSET_NUM; i++) {
                    this->pdu_meta_data_->asset_pdu_check_status[i] = false;
                    for (int j = 0; j < HAKO_PDU_CHANNEL_MAX; j++) {
                        hako_atomic_store_bool(&this->pdu_meta_data_->atomic_is_rbusy[i][j], false);
                        hako_atomic_store_u32(&this->pdu_meta_data_->atomic_pdu_read_version[i][j], 0);
                    }
                }
                for (int i = 0; i < HAKO_PDU_CHANNEL_MAX; i++) {
                    //this->pdu_meta_data_->channel[i].offset = 0;
                    //this->pdu_meta_data_->channel[i].size = 0;
                    if (i == 0) {
                        hako_atomic_store_bool(&this->pdu_meta_data_->atomic_is_channel_table_busy, false);
                    }
                    hako_atomic_store_bool(&this->pdu_meta_data_->atomic_is_rbusy_for_external[i], false);
                    hako_atomic_store_bool(&this->pdu_meta_data_->atomic_is_dirty[i], false);
                    hako_atomic_store_bool(&this->pdu_meta_data_->atomic_is_wbusy[i], false);
                    hako_atomic_store_u32(&this->pdu_meta_data_->atomic_pdu_write_version[i], 0);
                }
                uint64_t total_size = this->pdu_total_size();
                if (total_size > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
                    release_pdu_init_lock(init_lock);
                    return;
                }
                size_t total_size_size_t = static_cast<size_t>(total_size);
                memset(this->pdu_, 0, total_size_size_t);
                std::cout << "INFO: pdu reset cleared buffer size=" << total_size << std::endl;
            }
            this->master_shmp_->unlock_memory(HAKO_SHARED_MEMORY_ID_0);
            this->rebuild_pdu_channel_index();
            release_pdu_init_lock(init_lock);
        }
        bool is_pdu_created()
        {
            if ((this->pdu_ == nullptr) && (this->pdu_meta_data_->asset_num > 0)) {
                this->load();
            }
            if (this->pdu_meta_data_->asset_num == 0) {
                return false;
            }
            else {
                return true;
            }
        }
        bool load(bool is_debug = true)
        {
            HakoFlockObjectType* init_lock = acquire_pdu_init_lock();
            if (init_lock == nullptr) {
                return false;
            }
            if (this->pdu_ != nullptr) {
                release_pdu_init_lock(init_lock);
                return true;
            }
            uint64_t total_size = this->pdu_total_size();
            if (total_size > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
                release_pdu_init_lock(init_lock);
                return false;
            }
            size_t total_size_size_t = static_cast<size_t>(total_size);
            void *datap = this->asset_shmp_->load_memory(HAKO_SHARED_MEMORY_ID_1, total_size_size_t);
            if (datap == nullptr) {
                release_pdu_init_lock(init_lock);
                return false;
            }
#ifdef HAKO_CORE_EXTENSION
            std::cout << "INFO: HakoMasterData::load() called: master_ext_ = " << this->master_ext_ << std::endl;
            if (this->master_ext_ != nullptr) {
                this->master_ext_->on_pdu_data_load();
            }
#endif
            if (is_debug) {
                std::cout << "LOADED: PDU DATA" << std::endl;
            }
            HAKO_LOG_INFO("LOADED PDU DATA");
            this->pdu_ = static_cast<char*>(datap);
            this->rebuild_pdu_channel_index();
            release_pdu_init_lock(init_lock);
            return true;
        }
        uint64_t pdu_total_size()
        {
            uint64_t total_size = 0;
            for (int i = 0; i < HAKO_PDU_CHANNEL_MAX; i++) {
                uint64_t ch_size = this->pdu_meta_data_->channel[i].size;
                if (ch_size > std::numeric_limits<uint64_t>::max() - total_size) {
                    return UINT64_MAX;
                }
                total_size += ch_size;
            }
            return total_size;
        }
        /*
         * for master api
         */
        void destroy()
        {
            if (this->asset_shmp_ != nullptr) {
                this->asset_shmp_->destroy_memory(HAKO_SHARED_MEMORY_ID_1);
                this->asset_shmp_ = nullptr;
                this->pdu_meta_data_ = nullptr;
                this->pdu_ = nullptr;
            }
       }
#ifdef HAKO_CORE_EXTENSION
        void register_asset_extension(std::shared_ptr<extension::IHakoAssetExtension> asset_extension)
        {
            this->asset_extension_ = asset_extension;
        }
        void register_master_extension(std::shared_ptr<extension::IHakoMasterExtension> master_ext)
        {
            this->master_ext_ = master_ext;
        }
        std::shared_ptr<extension::IHakoAssetExtension> get_asset_extension()
        {
            return this->asset_extension_;
        }
#endif
    private:
        struct PduChannelKey {
            std::string robo_name;
            HakoPduChannelIdType logical_channel_id;
            bool operator==(const PduChannelKey& other) const
            {
                return (this->logical_channel_id == other.logical_channel_id) && (this->robo_name == other.robo_name);
            }
        };
        struct PduChannelKeyHash {
            std::size_t operator()(const PduChannelKey& key) const
            {
                std::size_t h1 = std::hash<std::string>{}(key.robo_name);
                std::size_t h2 = std::hash<HakoPduChannelIdType>{}(key.logical_channel_id);
                return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
            }
        };
        char*               pdu_;
        HakoPduMetaDataType *pdu_meta_data_ = nullptr;
        mutable std::shared_mutex pdu_channel_cache_mutex_;
        std::unordered_map<PduChannelKey, HakoPduChannelIdType, PduChannelKeyHash> pdu_channel_cache_;
#ifdef HAKO_CORE_EXTENSION
        std::shared_ptr<extension::IHakoAssetExtension> asset_extension_ = nullptr;
        std::shared_ptr<extension::IHakoMasterExtension> master_ext_ = nullptr;
#endif
        /**
         * TODO
         * なぜかmaster_shmp_にHAKO_SHARED_MEMORY_ID_1を追加しようとすると
         * load()で変なアドレスが帰ってくる。。おそらくHakoSharedMemoryが
         * 複数 key 対応できてないような気がする。
         * 一旦は、実装スピード重視で、HakoSharedMemoryは 1 key のみの制限をつける
         */
        std::shared_ptr<hako::utils::HakoSharedMemory>  asset_shmp_;
        std::shared_ptr<hako::utils::HakoSharedMemory>  master_shmp_;
    };
}

#endif /* _HAKO_PDU_DATA_HPP_ */
