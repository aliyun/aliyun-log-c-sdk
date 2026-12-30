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

struct _log_http_client_option
{
    int max_idle_conns;   // max idle CURL handles cached in pool, <= 0 uses default (8)
    int max_idle_sec;     // max idle seconds before a cached handle is evicted, <= 0 uses default (55)
    int max_lifetime_sec; // max handle lifetime seconds since creation (prevents SLB pinning), <= 0 uses default (300)
};
typedef struct _log_http_client_option log_http_client_option;

typedef struct _log_http_client log_http_client;

LOG_EXPORT log_http_client * log_http_client_create(const log_http_client_option * option);
LOG_EXPORT void log_http_client_destroy(log_http_client * client);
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
