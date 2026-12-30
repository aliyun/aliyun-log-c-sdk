#include "log_util.h"
#include "log_api.h"
#include "log_producer_config.h"
#include "log_producer_client.h"
#include "log_config.h"
#include <pthread.h>
#include <string.h>
#include <stdio.h>

static void on_log_send_done(const char * config_name,
                             log_producer_result result,
                             size_t log_bytes,
                             size_t compressed_bytes,
                             const char * req_id,
                             const char * error_message,
                             const unsigned char * raw_buffer)
{
    (void)log_bytes;
    (void)compressed_bytes;
    (void)raw_buffer;
    if (result == LOG_PRODUCER_OK)
    {
        printf("[producer] send ok, logstore=%s, req_id=%s\n",
               config_name ? config_name : "",
               req_id ? req_id : "");
    }
    else
    {
        printf("[producer] send fail, logstore=%s, result=%d, req_id=%s, msg=%s\n",
               config_name ? config_name : "",
               result,
               req_id ? req_id : "",
               error_message ? error_message : "");
    }
}

static lz4_log_buf * build_sample_log_buf(const char * value)
{
    log_group_builder * bder = log_group_create();
    char * keys[1] = { "key" };
    char * vals[1] = { (char *)value };
    size_t key_lens[1] = { strlen(keys[0]) };
    size_t val_lens[1] = { strlen(vals[0]) };
    add_log_full(bder, (uint32_t)time(NULL), 1, keys, key_lens, vals, val_lens);

    lz4_log_buf * buf = serialize_to_proto_buf_with_malloc_lz4(bder);
    log_group_destroy(bder);
    return buf;
}

/*
 * @note 99% of cases should use the Producer API (producer_with_connection_reuse).
 * The low-level post_logs_from_lz4buf_with_client examples below are only for
 * SDK developers or callers invoking log_api.h directly.
 */

/* Example 1: Single-threaded direct post_logs_from_lz4buf_with_client */
static void post_logs_with_connection_reuse(void)
{
    sls_log_init(LOG_GLOBAL_ALL);

    log_http_client_option client_opt;
    memset(&client_opt, 0, sizeof(client_opt));
    client_opt.max_idle_conns = 8;
    client_opt.max_idle_sec = 55;
    client_opt.max_lifetime_sec = 300;

    /* Pass NULL instead of &client_opt to use all defaults */
    log_http_client * client = log_http_client_create(&client_opt);
    if (client == NULL)
    {
        printf("log_http_client_create failed\n");
        sls_log_destroy();
        return;
    }

    int i = 0;
    for (; i < 5; ++i)
    {
        lz4_log_buf * buf = build_sample_log_buf("value");
        if (buf == NULL)
        {
            printf("serialize_to_proto_buf_with_malloc_lz4 failed\n");
            break;
        }

        log_post_option option;
        memset(&option, 0, sizeof(option));
        option.connect_timeout = 10;
        option.operation_timeout = 15;
        option.compress_type = LOG_COMPRESS_LZ4;

        /* Pass NULL client to fall back to short-lived connection (same as post_logs_from_lz4buf) */
        post_log_result * rst = post_logs_from_lz4buf_with_client(
            client,
            LOG_ENDPOINT,
            ACCESS_KEY_ID,
            ACCESS_KEY_SECRET,
            NULL,
            PROJECT_NAME,
            LOGSTORE_NAME,
            buf,
            &option,
            AUTH_VERSION_1,
            NULL);

        if (rst != NULL)
        {
            printf("[direct] req=%d status=%d req_id=%s\n",
                   i,
                   rst->statusCode,
                   rst->requestID ? rst->requestID : "");
            post_log_result_destroy(rst);
        }
        free_lz4_log_buf(buf);
    }

    /* Optional: proactively evict expired idle handles during long quiet periods */
    log_http_client_evict_idle(client);

    /* Must destroy log_http_client before sls_log_destroy() */
    log_http_client_destroy(client);
    sls_log_destroy();
}

typedef struct _shared_client_worker_arg
{
    log_http_client * client;
    int worker_id;
} shared_client_worker_arg;

static void * shared_client_worker(void * arg)
{
    shared_client_worker_arg * w = (shared_client_worker_arg *)arg;
    int i = 0;
    for (; i < 3; ++i)
    {
        lz4_log_buf * buf = build_sample_log_buf("mt_value");
        if (buf == NULL)
        {
            break;
        }

        log_post_option option;
        memset(&option, 0, sizeof(option));
        option.connect_timeout = 10;
        option.operation_timeout = 15;
        option.compress_type = LOG_COMPRESS_LZ4;

        /* Thread-safe: multiple threads share the same log_http_client instance */
        post_log_result * rst = post_logs_from_lz4buf_with_client(
            w->client,
            LOG_ENDPOINT,
            ACCESS_KEY_ID,
            ACCESS_KEY_SECRET,
            NULL,
            PROJECT_NAME,
            LOGSTORE_NAME,
            buf,
            &option,
            AUTH_VERSION_1,
            NULL);

        if (rst != NULL)
        {
            printf("[direct-mt] worker=%d req=%d status=%d req_id=%s\n",
                   w->worker_id,
                   i,
                   rst->statusCode,
                   rst->requestID ? rst->requestID : "");
            post_log_result_destroy(rst);
        }
        free_lz4_log_buf(buf);
    }
    return NULL;
}

/* Example 2: Multi-threaded direct calls sharing one log_http_client */
static void post_logs_with_shared_client_mt(void)
{
    sls_log_init(LOG_GLOBAL_ALL);

    log_http_client * client = log_http_client_create(NULL);
    if (client == NULL)
    {
        printf("log_http_client_create failed\n");
        sls_log_destroy();
        return;
    }

    pthread_t threads[2];
    shared_client_worker_arg args[2];
    int t = 0;
    for (; t < 2; ++t)
    {
        args[t].client = client;
        args[t].worker_id = t;
        pthread_create(&threads[t], NULL, shared_client_worker, &args[t]);
    }
    for (t = 0; t < 2; ++t)
    {
        pthread_join(threads[t], NULL);
    }

    /* Join all worker threads before destroying client, and destroy client before sls_log_destroy() */
    log_http_client_destroy(client);
    sls_log_destroy();
}

/* Example 3: Producer with optional HTTP connection reuse enabled */
static void producer_with_connection_reuse(void)
{
    if (log_producer_env_init(LOG_GLOBAL_ALL) != LOG_PRODUCER_OK)
    {
        return;
    }

    log_producer_config * config = create_log_producer_config();
    log_producer_config_set_endpoint(config, LOG_ENDPOINT);
    log_producer_config_set_project(config, PROJECT_NAME);
    log_producer_config_set_logstore(config, LOGSTORE_NAME);
    log_producer_config_set_access_id(config, ACCESS_KEY_ID);
    log_producer_config_set_access_key(config, ACCESS_KEY_SECRET);
    log_producer_config_set_send_thread_count(config, 2);

    /* Enable HTTP connection reuse (disabled by default) */
    log_producer_config_set_reuse_connection(config, 1);
    /* Optional tuning (<= 0 or unset uses defaults) */
    log_producer_config_set_max_idle_conns(config, 8);
    log_producer_config_set_max_idle_sec(config, 55);
    log_producer_config_set_max_lifetime_sec(config, 300);

    log_producer * producer = create_log_producer(config, on_log_send_done);
    if (producer == NULL)
    {
        destroy_log_producer_config(config);
        log_producer_env_destroy();
        return;
    }

    log_producer_client * client = get_log_producer_client(producer, NULL);
    int i = 0;
    for (; i < 5; ++i)
    {
        log_producer_client_add_log(client, 2, "key", "value");
    }

    destroy_log_producer(producer);
    log_producer_env_destroy();
}

int main(void)
{
    post_logs_with_connection_reuse();
    post_logs_with_shared_client_mt();
    producer_with_connection_reuse();
    return 0;
}
