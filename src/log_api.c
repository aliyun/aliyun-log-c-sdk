#include "log_util.h"
#include "log_api.h"
#include <curl/curl.h>
#include <string.h>
#include "sds.h"
#include "inner_log.h"
#include <stdio.h>
#include <time.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>
#include "log_multi_thread.h"

#ifndef CURL_VERSION_BITS
#define CURL_VERSION_BITS(x,y,z) ((x)<<16|(y)<<8|(z))
#endif

#ifndef CURL_AT_LEAST_VERSION
#define CURL_AT_LEAST_VERSION(x,y,z) \
  (LIBCURL_VERSION_NUM >= CURL_VERSION_BITS(x, y, z))
#endif

#if CURL_AT_LEAST_VERSION(7, 49, 0)
#define SLS_HAS_CONNECT_TO 1
#endif

#define LOG_HTTP_CLIENT_DEFAULT_MAX_IDLE_CONNS 8
#define LOG_HTTP_CLIENT_DEFAULT_MAX_IDLE_SEC 55
#define LOG_HTTP_CLIENT_DEFAULT_MAX_LIFETIME_SEC 300
#define LOG_HTTP_CLIENT_DEFAULT_TCP_KEEPIDLE_SEC 60
#define LOG_HTTP_CLIENT_DEFAULT_TCP_KEEPINTVL_SEC 15

typedef struct _log_http_conn_node
{
    CURL * curl;
    int64_t created_at;
    int64_t last_used_at;
    struct _log_http_conn_node * prev;
    struct _log_http_conn_node * next;
} log_http_conn_node;

struct _log_http_client
{
    CRITICALSECTION lock;
    log_http_conn_node * idle_head;
    log_http_conn_node * idle_tail;
    int idle_count;
    int max_idle_conns;
    int max_idle_sec;
    int max_lifetime_sec;
};

static int64_t _log_monotonic_sec(void)
{
#if defined(WIN32)
    return (int64_t)(GetTickCount() / 1000);
#elif defined(CLOCK_MONOTONIC)
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
    {
        return (int64_t)ts.tv_sec;
    }
    return (int64_t)time(NULL);
#else
    return (int64_t)time(NULL);
#endif
}

static int _log_http_conn_is_expired(const log_http_client * client, const log_http_conn_node * node, int64_t now)
{
    if (now < node->last_used_at || (now - node->last_used_at) >= client->max_idle_sec)
    {
        return 1;
    }
    if (now < node->created_at || (now - node->created_at) >= client->max_lifetime_sec)
    {
        return 1;
    }
    return 0;
}

static void _log_http_conn_list_cleanup(log_http_conn_node * head)
{
    while (head != NULL)
    {
        log_http_conn_node * next = head->next;
        if (head->curl != NULL)
        {
            curl_easy_cleanup(head->curl);
        }
        free(head);
        head = next;
    }
}

log_http_client * log_http_client_create(const log_http_client_option * option)
{
    log_http_client * client = (log_http_client *)malloc(sizeof(log_http_client));
    if (client == NULL)
    {
        return NULL;
    }
    memset(client, 0, sizeof(log_http_client));
    client->max_idle_conns = (option != NULL && option->max_idle_conns > 0)
        ? option->max_idle_conns
        : LOG_HTTP_CLIENT_DEFAULT_MAX_IDLE_CONNS;
    client->max_idle_sec = (option != NULL && option->max_idle_sec > 0)
        ? option->max_idle_sec
        : LOG_HTTP_CLIENT_DEFAULT_MAX_IDLE_SEC;
    client->max_lifetime_sec = (option != NULL && option->max_lifetime_sec > 0)
        ? option->max_lifetime_sec
        : LOG_HTTP_CLIENT_DEFAULT_MAX_LIFETIME_SEC;
    client->lock = CreateCriticalSection();
    return client;
}

void log_http_client_destroy(log_http_client * client)
{
    if (client == NULL)
    {
        return;
    }
    log_http_conn_node * detached = NULL;
    CS_ENTER(client->lock);
    detached = client->idle_head;
    client->idle_head = NULL;
    client->idle_tail = NULL;
    client->idle_count = 0;
    CS_LEAVE(client->lock);

    _log_http_conn_list_cleanup(detached);
    DeleteCriticalSection(client->lock);
    free(client);
}

void log_http_client_evict_idle(log_http_client * client)
{
    if (client == NULL)
    {
        return;
    }
    int64_t now = _log_monotonic_sec();
    log_http_conn_node * expired = NULL;

    CS_ENTER(client->lock);
    log_http_conn_node * node = client->idle_head;
    while (node != NULL)
    {
        log_http_conn_node * next = node->next;
        if (_log_http_conn_is_expired(client, node, now))
        {
            if (node->prev != NULL)
            {
                node->prev->next = node->next;
            }
            else
            {
                client->idle_head = node->next;
            }
            if (node->next != NULL)
            {
                node->next->prev = node->prev;
            }
            else
            {
                client->idle_tail = node->prev;
            }
            client->idle_count--;
            node->prev = NULL;
            node->next = expired;
            expired = node;
        }
        node = next;
    }
    CS_LEAVE(client->lock);

    _log_http_conn_list_cleanup(expired);
}

static CURL * _log_http_client_acquire(log_http_client * client, int64_t * out_created_at)
{
    int64_t now = _log_monotonic_sec();
    log_http_conn_node * expired = NULL;
    log_http_conn_node * picked = NULL;

    CS_ENTER(client->lock);
    while (client->idle_head != NULL)
    {
        log_http_conn_node * node = client->idle_head;
        client->idle_head = node->next;
        if (client->idle_head != NULL)
        {
            client->idle_head->prev = NULL;
        }
        else
        {
            client->idle_tail = NULL;
        }
        client->idle_count--;
        node->prev = NULL;

        if (_log_http_conn_is_expired(client, node, now))
        {
            node->next = expired;
            expired = node;
            continue;
        }
        node->next = NULL;
        picked = node;
        break;
    }
    CS_LEAVE(client->lock);

    _log_http_conn_list_cleanup(expired);

    if (picked != NULL)
    {
        CURL * curl = picked->curl;
        *out_created_at = picked->created_at;
        free(picked);
        return curl;
    }
    *out_created_at = now;
    return curl_easy_init();
}

static void _log_http_client_release(log_http_client * client, CURL * curl, int64_t created_at, int healthy)
{
    if (curl == NULL)
    {
        return;
    }
    if (!healthy)
    {
        curl_easy_cleanup(curl);
        return;
    }
    int64_t now = _log_monotonic_sec();
    if (now < created_at || (now - created_at) >= client->max_lifetime_sec)
    {
        curl_easy_cleanup(curl);
        return;
    }

    curl_easy_reset(curl);

    log_http_conn_node * node = (log_http_conn_node *)malloc(sizeof(log_http_conn_node));
    if (node == NULL)
    {
        curl_easy_cleanup(curl);
        return;
    }
    node->curl = curl;
    node->created_at = created_at;
    node->last_used_at = now;
    node->prev = NULL;
    node->next = NULL;

    log_http_conn_node * evicted = NULL;
    CS_ENTER(client->lock);
    node->next = client->idle_head;
    if (client->idle_head != NULL)
    {
        client->idle_head->prev = node;
    }
    else
    {
        client->idle_tail = node;
    }
    client->idle_head = node;
    client->idle_count++;

    if (client->idle_count > client->max_idle_conns && client->idle_tail != NULL)
    {
        evicted = client->idle_tail;
        client->idle_tail = evicted->prev;
        if (client->idle_tail != NULL)
        {
            client->idle_tail->next = NULL;
        }
        else
        {
            client->idle_head = NULL;
        }
        client->idle_count--;
        evicted->prev = NULL;
        evicted->next = NULL;
    }
    CS_LEAVE(client->lock);

    if (evicted != NULL)
    {
        if (evicted->curl != NULL)
        {
            curl_easy_cleanup(evicted->curl);
        }
        free(evicted);
    }
}

log_status_t sls_log_init(int32_t log_global_flag)
{
    CURLcode ecode;
    if ((ecode = curl_global_init(log_global_flag)) != CURLE_OK)
    {
        aos_error_log("curl_global_init failure, code:%d %s.\n", ecode, curl_easy_strerror(ecode));
        return -1;
    }
    return 0;
}
void sls_log_destroy()
{
    curl_global_cleanup();
}

static size_t write_data(void *ptr, size_t size, size_t nmemb, void *stream)
{
    size_t totalLen = size * nmemb;
    //printf("body  ---->  %d  %s \n", (int) (totalLen, (const char*) ptr);
    sds * buffer = (sds *)stream;
    if (*buffer == NULL)
    {
        *buffer = sdsnewEmpty(256);
    }
    *buffer = sdscpylen(*buffer, ptr, totalLen);
    return totalLen;
}

static size_t header_callback(void *ptr, size_t size, size_t nmemb, void *stream)
{
    size_t totalLen = size * nmemb;
    //printf("header  ---->  %d  %s \n", (int) (totalLen), (const char*) ptr);
    sds * buffer = (sds *)stream;
    // only copy header start with x-log-
    if (totalLen > 6 && memcmp(ptr, "x-log-", 6) == 0)
    {
        *buffer = sdscpylen(*buffer, ptr, totalLen);
    }
    return totalLen;
}

static const char sls_month_snames[12][4] =
        {
                "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
        };
static const char sls_day_snames[7][4] =
        {
                "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"
        };

void sls_rfc822_date(char *date_str, struct tm * xt)
{
    const char *s = NULL;
    int real_year = 2000;


    /* example: "Sat, 08 Jan 2000 18:31:41 GMT" */
    /*           12345678901234567890123456789  */

    s = &sls_day_snames[xt->tm_wday][0];
    *date_str++ = *s++;
    *date_str++ = *s++;
    *date_str++ = *s++;
    *date_str++ = ',';
    *date_str++ = ' ';
    *date_str++ = xt->tm_mday / 10 + '0';
    *date_str++ = xt->tm_mday % 10 + '0';
    *date_str++ = ' ';
    s = &sls_month_snames[xt->tm_mon][0];
    *date_str++ = *s++;
    *date_str++ = *s++;
    *date_str++ = *s++;
    *date_str++ = ' ';
    real_year = 1900 + xt->tm_year;
    /* This routine isn't y10k ready. */
    *date_str++ = real_year / 1000 + '0';
    *date_str++ = real_year % 1000 / 100 + '0';
    *date_str++ = real_year % 100 / 10 + '0';
    *date_str++ = real_year % 10 + '0';
    *date_str++ = ' ';
    *date_str++ = xt->tm_hour / 10 + '0';
    *date_str++ = xt->tm_hour % 10 + '0';
    *date_str++ = ':';
    *date_str++ = xt->tm_min / 10 + '0';
    *date_str++ = xt->tm_min % 10 + '0';
    *date_str++ = ':';
    *date_str++ = xt->tm_sec / 10 + '0';
    *date_str++ = xt->tm_sec % 10 + '0';
    *date_str++ = ' ';
    *date_str++ = 'G';
    *date_str++ = 'M';
    *date_str++ = 'T';
    *date_str++ = 0;
    return;
}

void get_now_time_str(char * buffer, int bufLen)
{
    time_t rawtime;
    struct tm timeinfo;
    time (&rawtime);
    gmtime_r(&rawtime, &timeinfo);
    sls_rfc822_date(buffer, &timeinfo);
}

void post_log_result_destroy(post_log_result * result)
{
    if (result != NULL)
    {
        if (result->errorMessage != NULL)
        {
            sdsfree(result->errorMessage);
        }
        if (result->requestID != NULL)
        {
            sdsfree(result->requestID);
        }
        free(result);
    }
}

void buildSignKey(const char *key, const char *region, const char *date, const char *stringToSign, char *result) {
    unsigned char sign_key[HMAC_MAX_MD_CBLOCK];
    unsigned char sign_date[HMAC_MAX_MD_CBLOCK];
    unsigned char sign_region[HMAC_MAX_MD_CBLOCK];
    unsigned char sign_service[HMAC_MAX_MD_CBLOCK];
    unsigned char sign_request[HMAC_MAX_MD_CBLOCK];
    unsigned int len;

    snprintf((char *)sign_key, sizeof(sign_key), "aliyun_v4%s", key);
    HMAC(EVP_sha256(), sign_key, strlen((char *)sign_key), (const unsigned char *)date, strlen(date), sign_date, &len);
    HMAC(EVP_sha256(), sign_date, len, (const unsigned char *)region, strlen(region), sign_region, &len);
    HMAC(EVP_sha256(), sign_region, len, (const unsigned char *)"sls", strlen("sls"), sign_service, &len);
    HMAC(EVP_sha256(), sign_service, len, (const unsigned char *)"aliyun_v4_request", strlen("aliyun_v4_request"), sign_request, &len);
    HMAC(EVP_sha256(), sign_request, len, (const unsigned char *)stringToSign, strlen(stringToSign), sign_key, &len);

    // transfer to hex
    unsigned int i;
    for (i = 0; i < len; i++)
    {
        sprintf(result + (i * 2), "%02x", sign_key[i]);
    }
}

post_log_result * post_logs_from_lz4buf(const char *endpoint, const char * accesskeyId, const char *accessKey, const char *stsToken, const char *project, const char *logstore, lz4_log_buf * buffer, log_post_option * option, auth_version version, const char *region)
{
    return post_logs_from_lz4buf_with_client(NULL, endpoint, accesskeyId, accessKey, stsToken, project, logstore, buffer, option, version, region);
}

post_log_result * post_logs_from_lz4buf_with_client(log_http_client * client, const char *endpoint, const char * accesskeyId, const char *accessKey, const char *stsToken, const char *project, const char *logstore, lz4_log_buf * buffer, log_post_option * option, auth_version version, const char *region)
{
    post_log_result * result = (post_log_result *)malloc(sizeof(post_log_result));
    memset(result, 0, sizeof(post_log_result));
    int64_t handle_created_at = 0;
    CURL *curl = (client != NULL) ? _log_http_client_acquire(client, &handle_created_at) : curl_easy_init();
    if (curl != NULL)
    {
        int using_https = (option != NULL) ? option->using_https : 0;
#if SLS_HAS_CONNECT_TO
        const char *remote_address = (option != NULL) ? option->remote_address : NULL;
#endif
        int compress_type = (option != NULL) ? option->compress_type : LOG_COMPRESS_NONE;

        // url
        sds url = NULL;
        if (using_https) {
            url = sdsnew("https://");
        } else {
            url = sdsnew("http://");
        }

        url = sdscat(url, project);
        url = sdscat(url, ".");
        url = sdscat(url, endpoint);
        url = sdscat(url, "/logstores/");
        url = sdscat(url, logstore);
        url = sdscat(url, "/shards/lb");

        curl_easy_setopt(curl, CURLOPT_URL, url);
        struct curl_slist *connect_to = NULL;
#if SLS_HAS_CONNECT_TO
        if (remote_address != NULL)
        {
            // example.com::192.168.1.5:
            sds connect_to_item = sdsnew(project);
            connect_to_item = sdscat(connect_to_item, ".");
            connect_to_item = sdscat(connect_to_item, endpoint);
            connect_to_item = sdscat(connect_to_item, "::");
            connect_to_item = sdscat(connect_to_item, remote_address);
            connect_to_item = sdscat(connect_to_item, ":");

            connect_to = curl_slist_append(NULL, connect_to_item);
            curl_easy_setopt(curl, CURLOPT_CONNECT_TO, connect_to);
            sdsfree(connect_to_item);
        }
#endif

        char nowTime[64];
        get_now_time_str(nowTime, 64);

        char md5Buf[33];
        md5Buf[32] = '\0';
        md5_to_string((const char *)buffer->data, buffer->length, (char *)md5Buf);


        //puts(md5Buf);
        //puts(nowTime);

        struct curl_slist* headers = NULL;
        
        const char* compress_type_str = "";
        int is_compressed = 0;
        switch (compress_type)
        {
        case LOG_COMPRESS_LZ4:
            headers = curl_slist_append(headers, "x-log-compresstype:lz4");
            compress_type_str = "x-log-compresstype:lz4\n";
            is_compressed = 1;
            break;
        case LOG_COMPRESS_ZSTD:
            headers = curl_slist_append(headers, "x-log-compresstype:zstd");
            compress_type_str = "x-log-compresstype:zstd\n";
            is_compressed = 1;
            break;
        case LOG_COMPRESS_NONE:
            break;
        default:
            aos_error_log("unsuported compresstype %d", compress_type);
        }

        if (version == AUTH_VERSION_4)
        {
            sds headerRawLen = sdsnewEmpty(64);
            headerRawLen = sdscatprintf(headerRawLen, "x-log-bodyrawsize:%d", (int)buffer->raw_length);
            headers=curl_slist_append(headers, headerRawLen);
            headers=curl_slist_append(headers, "Content-Type:application/x-protobuf");
            sds headerLen= sdsnewEmpty(64);
            headerLen = sdscatprintf(headerLen, "Content-Length:%d", (int)buffer->length);
            headers=curl_slist_append(headers, headerLen);
            headers=curl_slist_append(headers, "x-log-apiversion:0.6.0");

            sds headerHost = sdsnewEmpty(128);
            headerHost = sdscatprintf(headerHost, "Host:%s.%s", project, endpoint);
            headers=curl_slist_append(headers, headerHost);
            
            if (stsToken != NULL)
            {
                sds tokenHeader = sdsnew("x-acs-security-token:");
                tokenHeader = sdscat(tokenHeader, stsToken);
                headers=curl_slist_append(headers, tokenHeader);
                sdsfree(tokenHeader);
            }

            char* contentSha256 = NULL;
            if (buffer->data != NULL)
            {
                contentSha256 = sha256_hash_to_hex((const char *)buffer->data, buffer->length);
            }
            else
            {
                contentSha256 = strdup("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
            }
            sds contentSha256Sds = sdsnewEmpty(128);
            contentSha256Sds = sdscatprintf(contentSha256Sds, "x-log-content-sha256:%s", contentSha256);

            headers=curl_slist_append(headers, contentSha256Sds);

            time_t currentEpochTime = time(NULL);
            struct tm *utcTime = gmtime(&currentEpochTime);
            char currentTime[20];
            char currentDate[9];
            strftime(currentTime, sizeof(currentTime), "%Y%m%dT%H%M%SZ", utcTime);
            strftime(currentDate, sizeof(currentDate), "%Y%m%d", utcTime);

            sds signTime = sdsnewEmpty(64);
            signTime = sdscatprintf(signTime, "x-log-date:%s", currentTime);
            headers=curl_slist_append(headers, signTime);

            sds sigHeaders = sdsnewEmpty(128);
            sds headersToString = sdsnewEmpty(512);
            const char* compress_type_header_str = is_compressed ? "x-log-compresstype;" : "";
            if (stsToken == NULL)
            {
                sigHeaders = sdscatprintf(sigHeaders, "content-type;host;x-log-apiversion;x-log-bodyrawsize;%sx-log-content-sha256;x-log-date", compress_type_header_str);
            
                headersToString = sdscatprintf(headersToString,
                                          "content-type:application/x-protobuf\nhost:%s.%s\nx-log-apiversion:0.6.0\nx-log-bodyrawsize:%d\n%sx-log-content-sha256:%s\nx-log-date:%s\n",
                                           project, endpoint, (int)buffer->raw_length, compress_type_str, contentSha256, currentTime);
            }
            else
            {
                sigHeaders = sdscatprintf(sigHeaders, "content-type;host;x-acs-security-token;x-log-apiversion;x-log-bodyrawsize;%sx-log-content-sha256;x-log-date", compress_type_header_str);
            
                headersToString = sdscatprintf(headersToString,
                                          "content-type:application/x-protobuf\nhost:%s.%s\nx-acs-security-token:%s\nx-log-apiversion:0.6.0\nx-log-bodyrawsize:%d\n%sx-log-content-sha256:%s\nx-log-date:%s\n",
                                           project, endpoint, stsToken, (int)buffer->raw_length, compress_type_str, contentSha256, currentTime);
            }
            sds canonicalRequestStr = sdsnewEmpty(512);
            canonicalRequestStr = sdscatprintf(canonicalRequestStr,
                                              "POST\n/logstores/%s/shards/lb\n\n%s\n%s\n%s", // params is empty
                                              logstore, headersToString, sigHeaders, contentSha256);
            // todo build_canonical_request
            char* canonicalRequestStrSha256 = sha256_hash_to_hex(canonicalRequestStr, strlen(canonicalRequestStr));
            sds scope = sdsnewEmpty(128);
            scope = sdscatprintf(scope, "%s/%s/sls/aliyun_v4_request", currentDate, region);
            sds stringToSign = sdsnewEmpty(512);
            stringToSign = sdscatprintf(stringToSign,
                                        "SLS4-HMAC-SHA256\n%s\n%s\n%s",
                                        currentTime, scope, canonicalRequestStrSha256);
            sds signature = sdsnewEmpty(128);
            buildSignKey(accessKey, region, currentDate, stringToSign, signature);
            // todo build sign key
            sds headerSig = sdsnewEmpty(512);
            headerSig = sdscatprintf(headerSig, "Authorization:SLS4-HMAC-SHA256 Credential=%s/%s,Signature=%s", accesskeyId, scope, signature);
            headers=curl_slist_append(headers, headerSig);

            sdsfree(headerRawLen);
            sdsfree(headerLen);
            sdsfree(headerHost);
            sdsfree(contentSha256Sds);
            sdsfree(signTime);
            sdsfree(sigHeaders);
            sdsfree(headersToString);
            sdsfree(canonicalRequestStr);
            sdsfree(scope);
            sdsfree(stringToSign);
            sdsfree(signature);
            sdsfree(headerSig);
            free(contentSha256);
            free(canonicalRequestStrSha256);
        }
        else
        {
            headers=curl_slist_append(headers, "Content-Type:application/x-protobuf");
            headers=curl_slist_append(headers, "x-log-apiversion:0.6.0");
            if (stsToken != NULL)
            {
                sds tokenHeader = sdsnew("x-acs-security-token:");
                tokenHeader = sdscat(tokenHeader, stsToken);
                headers=curl_slist_append(headers, tokenHeader);
                sdsfree(tokenHeader);
            }
            headers=curl_slist_append(headers, "x-log-signaturemethod:hmac-sha256");
            sds headerTime = sdsnew("Date:");
            headerTime = sdscat(headerTime, nowTime);
            headers=curl_slist_append(headers, headerTime);
            sds headerMD5 = sdsnew("Content-MD5:");
            headerMD5 = sdscat(headerMD5, md5Buf);
            headers=curl_slist_append(headers, headerMD5);

            sds headerLen= sdsnewEmpty(64);
            headerLen = sdscatprintf(headerLen, "Content-Length:%d", (int)buffer->length);
            headers=curl_slist_append(headers, headerLen);

            sds headerRawLen = sdsnewEmpty(64);
            headerRawLen = sdscatprintf(headerRawLen, "x-log-bodyrawsize:%d", (int)buffer->raw_length);
            headers=curl_slist_append(headers, headerRawLen);

            sds headerHost = sdsnewEmpty(128);
            headerHost = sdscatprintf(headerHost, "Host:%s.%s", project, endpoint);
            headers=curl_slist_append(headers, headerHost);

            char sigBuf[65];
            sigBuf[64] = '\0';

            sds sigContent = sdsnewEmpty(512);
            if (stsToken == NULL)
            {
                sigContent = sdscatprintf(sigContent,
                                          "POST\n%s\napplication/x-protobuf\n%s\nx-log-apiversion:0.6.0\nx-log-bodyrawsize:%d\n%sx-log-signaturemethod:hmac-sha256\n/logstores/%s/shards/lb",
                                          md5Buf, nowTime, (int)buffer->raw_length, compress_type_str, logstore);
            }
            else
            {
                sigContent = sdscatprintf(sigContent,
                                          "POST\n%s\napplication/x-protobuf\n%s\nx-acs-security-token:%s\nx-log-apiversion:0.6.0\nx-log-bodyrawsize:%d\n%sx-log-signaturemethod:hmac-sha256\n/logstores/%s/shards/lb",
                                          md5Buf, nowTime, stsToken, (int)buffer->raw_length, compress_type_str, logstore);
            }

            //puts("#######################");
            //puts(sigContent);

            int destLen = signature_to_base64(sigContent, sdslen(sigContent), accessKey, strlen(accessKey), sigBuf);
            sigBuf[destLen] = '\0';
            //puts(sigBuf);
            sds headerSig = sdsnewEmpty(256);
            headerSig = sdscatprintf(headerSig, "Authorization:LOG %s:%s", accesskeyId, sigBuf);
            //puts(headerSig);
            headers=curl_slist_append(headers, headerSig);
            
            sdsfree(headerTime);
            sdsfree(headerMD5);
            sdsfree(headerLen);
            sdsfree(headerRawLen);
            sdsfree(headerHost);
            sdsfree(sigContent);
            sdsfree(headerSig);
        }



        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_POST, 1);

        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, (void *)buffer->data);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, buffer->length);


        curl_easy_setopt(curl, CURLOPT_FILETIME, 1);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 1);
        curl_easy_setopt(curl, CURLOPT_TCP_NODELAY, 1);
        curl_easy_setopt(curl, CURLOPT_NETRC, CURL_NETRC_IGNORED);

        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "log-c-lite_0.1.0");

        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15);

        if (client != NULL)
        {
#if CURL_AT_LEAST_VERSION(7, 25, 0)
            curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
            curl_easy_setopt(curl, CURLOPT_TCP_KEEPIDLE, (long)LOG_HTTP_CLIENT_DEFAULT_TCP_KEEPIDLE_SEC);
            curl_easy_setopt(curl, CURLOPT_TCP_KEEPINTVL, (long)LOG_HTTP_CLIENT_DEFAULT_TCP_KEEPINTVL_SEC);
#endif
#if CURL_AT_LEAST_VERSION(7, 65, 0)
            curl_easy_setopt(curl, CURLOPT_MAXAGE_CONN, (long)client->max_idle_sec);
#endif
#if CURL_AT_LEAST_VERSION(7, 80, 0)
            curl_easy_setopt(curl, CURLOPT_MAXLIFETIME_CONN, (long)client->max_lifetime_sec);
#endif
        }

        if (option != NULL)
        {
            // interface
            if (option->interface != NULL)
            {
                curl_easy_setopt(curl, CURLOPT_INTERFACE, option->interface);
            }
            if (option->operation_timeout > 0)
            {
                curl_easy_setopt(curl, CURLOPT_TIMEOUT, option->operation_timeout);
            }
            if (option->connect_timeout > 0)
            {
                curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, option->connect_timeout);
            }
        }



        sds header = sdsnewEmpty(64);
        sds body = NULL;


        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &header);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_callback);

        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_data);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);

        //curl_easy_setopt(curl,CURLOPT_VERBOSE,1); //打印调试信息

        CURLcode res = curl_easy_perform(curl);
        //printf("result : %s \n", curl_easy_strerror(res));
        long http_code;
        if (res == CURLE_OK)
        {
            if ((res = curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code)) != CURLE_OK)
            {
                printf("get info result : %s \n", curl_easy_strerror(res));
                result->statusCode = -2;
            } else {
                result->statusCode = http_code;
            }
        }
        else
        {
            if (body == NULL)
            {
                body = sdsnew(curl_easy_strerror(res));
            }
            else
            {
                body = sdscpy(body, curl_easy_strerror(res));
            }
            result->statusCode = -1 * (int)res;
        }
        // header and body 's pointer may be modified in callback (size > 256)
        if (sdslen(header) > 0)
        {
            result->requestID = header;
        }
        else
        {
            sdsfree(header);
            header = NULL;
        }
        // body will be NULL or a error string(net error or request error)
        result->errorMessage = body;


        if (client != NULL)
        {
            _log_http_client_release(client, curl, handle_created_at, res == CURLE_OK);
        }
        else
        {
            /* always cleanup */
            curl_easy_cleanup(curl);
        }
        curl_slist_free_all(headers); /* free the list again */
        sdsfree(url);
        if (connect_to != NULL)
        {
            curl_slist_free_all(connect_to);
        }
    }


    return result;
}
