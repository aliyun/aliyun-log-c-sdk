#ifndef LIBLOG_API_H
#define LIBLOG_API_H

#include "log_define.h"

#include "log_builder.h"
LOG_CPP_START

struct _log_post_option
{
    char * interface;   // net interface to send log, NULL as default
    char * remote_address; // remote_address to send log, NULL as default
    int connect_timeout; // connection timeout seconds, 0 as default
    int operation_timeout; // operation timeout seconds, 0 as default
    int compress_type; // 0 no compress, 1 lz4
    int using_https; // 0 http, 1 https
};
typedef struct _log_post_option log_post_option;

#define LOG_HTTP_CLIENT_DEFAULT_MAX_IDLE_CONNS 8
#define LOG_HTTP_CLIENT_DEFAULT_MAX_IDLE_SEC 55
#define LOG_HTTP_CLIENT_DEFAULT_MAX_LIFETIME_SEC 300

struct _log_http_client_option
{
    int max_idle_conns;   // max idle CURL handles cached in pool, <= 0 uses default (8)
    int max_idle_sec;     // max idle seconds before a cached handle is evicted, <= 0 uses default (55)
    int max_lifetime_sec; // max handle lifetime seconds since creation (prevents SLB pinning), <= 0 uses default (300)
};
typedef struct _log_http_client_option log_http_client_option;

typedef struct _log_http_client log_http_client;

/**
 * create a thread-safe HTTP connection pool for reusing connections across requests
 * @param option pool options; pass NULL (or set fields <= 0) to use defaults
 * @note when shared across multiple projects/endpoints, max_idle_conns caps cached
 *       CURL handles, while each handle internally caches up to libcurl's
 *       CURLOPT_MAXCONNECTS (default 5) underlying connections
 * @return client handle, or NULL on allocation failure
 */
LOG_EXPORT log_http_client * log_http_client_create(const log_http_client_option * option);

/**
 * destroy an HTTP connection pool and close all cached idle connections
 * @param client client handle; passing NULL is a safe no-op
 * @note NOT safe to run concurrently with in-flight calls; MUST be called after all
 *       in-flight post_logs_from_lz4buf_with_client / log_http_client_evict_idle
 *       calls have returned, and BEFORE sls_log_destroy()
 */
LOG_EXPORT void log_http_client_destroy(log_http_client * client);

/**
 * proactively evict expired idle connections from the pool
 * @param client client handle; passing NULL is a safe no-op
 * @note thread-safe
 */
LOG_EXPORT void log_http_client_evict_idle(log_http_client * client);

log_status_t sls_log_init(int32_t log_global_flag);
void sls_log_destroy();

post_log_result * post_logs_from_lz4buf(const char *endpoint,
                                        const char * accesskeyId,
                                        const char *accessKey,
                                        const char *stsToken,
                                        const char *project,
                                        const char *logstore,
                                        lz4_log_buf * buffer,
                                        log_post_option * option,
                                        auth_version version,
                                        const char *region);

/**
 * post logs using an optional thread-safe log_http_client connection pool
 * @param client connection pool handle; pass NULL for a short-lived connection
 *               (identical to post_logs_from_lz4buf)
 * @note thread-safe; a single log_http_client may be shared across worker threads.
 *       When shared across multiple projects/endpoints, max_idle_conns limits the
 *       number of cached CURL handles, each caching up to CURLOPT_MAXCONNECTS
 *       (default 5) underlying connections
 * @return post_log_result pointer to be freed with post_log_result_destroy
 */
LOG_EXPORT post_log_result * post_logs_from_lz4buf_with_client(log_http_client * client,
                                                               const char *endpoint,
                                                               const char * accesskeyId,
                                                               const char *accessKey,
                                                               const char *stsToken,
                                                               const char *project,
                                                               const char *logstore,
                                                               lz4_log_buf * buffer,
                                                               log_post_option * option,
                                                               auth_version version,
                                                               const char *region);

void post_log_result_destroy(post_log_result * result);

LOG_CPP_END
#endif
