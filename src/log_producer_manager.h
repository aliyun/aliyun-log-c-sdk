//
// Created by ZhangCheng on 20/11/2017.
//

#ifndef LOG_C_SDK_LOG_PRODUCER_MANAGER_H
#define LOG_C_SDK_LOG_PRODUCER_MANAGER_H

#include "log_define.h"
LOG_CPP_START

#include "log_producer_config.h"
#include "log_producer_sender.h"
#include "log_builder.h"
#include "log_queue.h"
#include "log_multi_thread.h"
#include "log_api.h"

typedef struct _log_producer_manager
{
    log_producer_config * producer_config;
    volatile uint32_t shutdown;
    volatile uint32_t networkRecover;
    volatile uint32_t totalBufferSize;
    log_queue * loggroup_queue;
    log_queue * sender_data_queue;
    THREAD * send_threads;
    THREAD flush_thread;
    CRITICALSECTION lock;
    COND triger_cond;
    log_group_builder * builder;
    int32_t firstLogTime;
    char * source;
    char * pack_prefix;
    volatile uint32_t pack_index;
    on_log_producer_send_done_function send_done_function;
    log_producer_send_param ** send_param_queue;
    uint64_t send_param_queue_size;
    volatile uint64_t send_param_queue_read;
    volatile uint64_t send_param_queue_write;
    ATOMICINT ref_count; // only used when global send thread works
    
    // Dynamic credentials cache
    log_producer_credentials * current_credentials;
    CRITICALSECTION credentials_lock;
    volatile int64_t last_credentials_fetch_time;

    // Optional HTTP connection pool
    log_http_client * http_client;
}log_producer_manager;

extern log_producer_manager * create_log_producer_manager(log_producer_config * producer_config);
extern void destroy_log_producer_manager(log_producer_manager * manager);

extern log_producer_result log_producer_manager_add_log(log_producer_manager * producer_manager, uint32_t log_time, int32_t pair_count, char ** keys, size_t * key_lens, char ** values, size_t * val_lens);

extern log_producer_result log_producer_manager_send_raw_buffer(log_producer_manager * producer_manager, size_t log_bytes, size_t compressed_bytes, const unsigned char * raw_buffer);

LOG_CPP_END

#endif //LOG_C_SDK_LOG_PRODUCER_MANAGER_H
