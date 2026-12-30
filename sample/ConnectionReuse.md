# HTTP 连接复用使用说明

HTTP 连接复用功能允许在多次日志上报之间复用底层 TCP/TLS 连接，降低建连与 TLS 握手耗时。该功能**默认关闭**，完全兼容原有接口与二进制 ABI，并兼容低版本 libcurl（7.29.0+）。

## 1. 方式一：底层直调接口开启连接复用（`post_logs_from_lz4buf_with_client`）

原有 `post_logs_from_lz4buf(...)` 保持不变，仍然每次使用短连接；传入 `NULL` 给 `post_logs_from_lz4buf_with_client(NULL, ...)` 也会退回短连接。

### 单线程使用

```c
sls_log_init(LOG_GLOBAL_ALL);

// 1. 创建连接池句柄（传 NULL 使用全部默认参数）
log_http_client_option client_opt;
memset(&client_opt, 0, sizeof(client_opt));
client_opt.max_idle_conns = 8;      // 最大空闲连接数
client_opt.max_idle_sec = 55;       // 单连接最大空闲秒数
client_opt.max_lifetime_sec = 300;  // 单连接最大存活秒数（防 SLB 长连接粘滞）

log_http_client * client = log_http_client_create(&client_opt);

// 2. 发送时传入 client 即可复用连接
post_log_result * rst = post_logs_from_lz4buf_with_client(
    client,
    endpoint, ak_id, ak_secret, sts_token,
    project, logstore, buf, &option, AUTH_VERSION_1, NULL);
post_log_result_destroy(rst);

// 3. 销毁顺序：必须在 sls_log_destroy() 之前销毁 client
log_http_client_destroy(client);
sls_log_destroy();
```

### 多线程共享使用（推荐）

`log_http_client` 内部线程安全，推荐在进程或模块级创建 1 个实例，由多个工作线程直接共享并发调用：

```c
log_http_client * g_client = log_http_client_create(NULL);

// 任意工作线程直接并发复用 g_client
void * worker(void * arg)
{
    post_log_result * rst = post_logs_from_lz4buf_with_client(
        g_client,
        endpoint, ak_id, ak_secret, sts_token,
        project, logstore, buf, &option, AUTH_VERSION_1, NULL);
    post_log_result_destroy(rst);
    return NULL;
}

// 所有工作线程 join 退出后再销毁
log_http_client_destroy(g_client);
sls_log_destroy();
```

如果业务存在长时间无请求且希望主动释放已过期的空闲连接，可定期调用：

```c
log_http_client_evict_idle(client);
```

## 2. 方式二：Producer 模式开启连接复用

在创建 `log_producer` 前调用 `log_producer_config_set_reuse_connection(config, 1)` 即可开启：

```c
log_producer_config * config = create_log_producer_config();
log_producer_config_set_endpoint(config, "cn-hangzhou.log.aliyuncs.com");
log_producer_config_set_project(config, "my-project");
log_producer_config_set_logstore(config, "my-logstore");
log_producer_config_set_access_id(config, "your_access_key_id");
log_producer_config_set_access_key(config, "your_access_key_secret");
log_producer_config_set_send_thread_count(config, 4);

// 开启 HTTP 连接复用（默认 0 关闭，非 0 开启）
log_producer_config_set_reuse_connection(config, 1);

// 可选：按需覆盖默认连接池参数（<= 0 或不设置则使用默认值）
log_producer_config_set_max_idle_conns(config, 8);
log_producer_config_set_max_idle_sec(config, 55);
log_producer_config_set_max_lifetime_sec(config, 300);

log_producer * producer = create_log_producer(config, on_log_send_done);
// ...
destroy_log_producer(producer);
```

Producer 开启后会自动覆盖以下全部发送路径：
- 独立发送线程池（`sendThreadCount > 0`）
- Flusher 线程直发（`sendThreadCount == 0`）
- 全局共享发送线程池（`log_producer_global_send_thread_init`，按 producer 独立隔离连接池）
- `log_producer_client_add_raw_log_buffer` 重启补发接口

同时 `log_producer_flush_thread` 会定期（约每秒）自动调用 `log_http_client_evict_idle` 清理过期空闲连接，并在 `destroy_log_producer` 完成在途发送后自动销毁连接池。

## 3. 参数与默认值说明

| 参数 | 说明 | 默认值（传 `<= 0` 或 `NULL` 时） |
|---|---|---|
| `max_idle_conns` | 连接池缓存的最大空闲连接数（超出时淘汰最冷连接） | `8`；Producer 未显式设置且 `send_thread_count > 8` 时自动取 `send_thread_count` |
| `max_idle_sec` | 单条空闲连接的最大空闲秒数 | `55` 秒（与 Go SDK 默认值一致，低于常见 60s SLB/NAT 超时及 SLS 服务端约 65s 空闲断开时间） |
| `max_lifetime_sec` | 单条连接自创建起的最大存活秒数（防止 SLB 长连接粘滞导致后端负载不均） | `300` 秒 |

## 4. 注意事项

- **销毁顺序**：直调模式下必须在所有工作线程不再使用 `client` 且调用 `sls_log_destroy()` **之前**调用 `log_http_client_destroy(client)`，否则可能导致在 `curl_global_cleanup()` 之后清理句柄。
- **异常连接自动淘汰**：当请求发生传输层错误（`res != CURLE_OK`，如超时、连接重置）或连接超过 `max_lifetime_sec` 时，SDK 会直接销毁该句柄，不会放回连接池。
- **协议与鉴权兼容**：同时支持 HTTP/HTTPS、V1/V4 签名与 STS 临时凭证；如果业务位于空闲超时更短的代理/NAT 后，可将 `max_idle_sec` 调小。

完整可编译示例参见 [log_connection_reuse_sample.c](log_connection_reuse_sample.c)。
