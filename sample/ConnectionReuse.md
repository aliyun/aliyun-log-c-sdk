# HTTP 连接复用使用说明

HTTP 连接复用功能允许 Producer 在多次日志上报之间复用底层 TCP/TLS 连接，降低建连与 TLS 握手耗时。该功能**默认关闭**，完全兼容原有接口与二进制 ABI，并兼容低版本 libcurl（7.29.0+）。

## 1. 开启连接复用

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
log_producer_client * client = get_log_producer_client(producer, NULL);

// 发送日志
log_producer_client_add_log(client, 4, "key1", "value1", "key2", "value2");

// 销毁 producer 时会在途发送完成后自动清理连接池
destroy_log_producer(producer);
```

完整示例可参见 [log_connection_reuse_sample.c](log_connection_reuse_sample.c)。

## 2. 参数与默认值说明

| 参数 | 说明 | 默认值（传 `<= 0` 或不设置时） |
|---|---|---|
| `max_idle_conns` | 连接池缓存的最大空闲连接数（超出时淘汰最冷连接） | `8`；Producer 未显式设置且 `send_thread_count > 8` 时自动取 `send_thread_count` |
| `max_idle_sec` | 单条空闲连接的最大空闲秒数 | `55` 秒（与 Go SDK 默认值一致，低于常见 60s SLB/NAT 超时及 SLS 服务端约 65s 空闲断开时间） |
| `max_lifetime_sec` | 单条连接自创建起的最大存活秒数（防止 SLB 长连接粘滞导致后端负载不均） | `300` 秒 |

## 3. 注意事项

- **异常连接自动淘汰**：当请求发生传输层错误（如超时、连接重置）或连接超过 `max_lifetime_sec` 时，SDK 会直接销毁该连接句柄，不会放回连接池。
- **协议与鉴权兼容**：同时支持 HTTP/HTTPS、V1/V4 签名与 STS 临时凭证。
- **短超时代理/NAT 场景**：如果业务位于空闲超时更短的代理或 NAT 网关后，可将 `max_idle_sec` 调小。
