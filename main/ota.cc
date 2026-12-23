#include "ota.h"
#include "system_info.h"
#include "settings.h"
#include "assets/lang_config.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <cJSON.h>
#include <esp_log.h>
#include <esp_partition.h>
#include <esp_ota_ops.h>
#include <esp_app_format.h>
#include <esp_efuse.h>
#include <esp_efuse_table.h>
#include <esp_heap_caps.h>
#ifdef SOC_HMAC_SUPPORTED
#include <esp_hmac.h>
#endif

#include <algorithm>
#include <charconv>
#include <cstring>
#include <expected>
#include <system_error>
#include <vector>

#define TAG "Ota"


Ota::Ota() {
#ifdef ESP_EFUSE_BLOCK_USR_DATA
    // Read Serial Number from efuse user_data
    uint8_t serial_number[33] = {0};
    if (esp_efuse_read_field_blob(ESP_EFUSE_USER_DATA, serial_number, 32 * 8) == ESP_OK) {
        if (serial_number[0] == 0) {
            has_serial_number_ = false;
        } else {
            serial_number_ = std::string(reinterpret_cast<char*>(serial_number), 32);
            has_serial_number_ = true;
        }
    }
#endif
}

Ota::~Ota() {
}

std::string Ota::GetCheckVersionUrl() {
    Settings settings("wifi", false);
    std::string url = settings.GetString("ota_url");
    if (url.empty()) {
        url = CONFIG_OTA_URL;
    }
    return url;
}

std::unique_ptr<Http> Ota::SetupHttp() {
    auto& board = Board::GetInstance();
    auto network = board.GetNetwork();
    auto http = network->CreateHttp(0);
    ApplyHeaders(http.get());
    return http;
}

// 审查 E-P3：esp-ml307 的 HttpClient::Open 发送成功后会 headers_.clear()——
// FollowRedirects 每跳 Close+Open 换 URL 时必须重放全部头，否则第二跳起
// Device-Id/UA/Accept-Language 全丢（目标有 UA 过滤时 403，升级链路整段失效）
void Ota::ApplyHeaders(Http* http) {
    auto& board = Board::GetInstance();
    auto user_agent = SystemInfo::GetUserAgent();
    http->SetHeader("Activation-Version", has_serial_number_ ? "2" : "1");
    http->SetHeader("Device-Id", SystemInfo::GetMacAddress().c_str());
    http->SetHeader("Client-Id", board.GetUuid());
    if (has_serial_number_) {
        http->SetHeader("Serial-Number", serial_number_.c_str());
    }
    http->SetHeader("User-Agent", user_agent);
    http->SetHeader("Accept-Language", Lang::CODE);
    http->SetHeader("Content-Type", "application/json");
}

/* 
 * Specification: https://ccnphfhqs21z.feishu.cn/wiki/FjW6wZmisimNBBkov6OcmfvknVd
 */
// 静态版本源（LAAP 远程升级，2026-12-21）：官方端点是 POST+设备信息协议，静态托管
// （Gitee raw 等）接不了——GET 拉版本描述 json，响应格式与官方 firmware 段一致：
// {"firmware":{"version":"x.y.z","url":"https://.../xiaozhi_x.y.z.bin"}}
// 手动跟随 3xx 重定向（最多 3 跳）：esp-ml307 自研 HTTP 栈不自动跟随，而 Gitee
// raw 直链是 302→签名 CDN（raw.giteeusercontent.com）。Location 相对路径按当前
// URL 的 origin 补全；url 参数被更新为最终地址（静态版本源 + bin 下载共用，2026-12-21）
static NetworkResult<> FollowRedirects(Http* http, const std::string& method,
                                       std::string& url,
                                       const std::function<void(Http*)>& reheaders = nullptr) {
    for (int hop = 0; hop < 3; hop++) {
        auto sc = http->GetStatusCode();
        if (!sc) return std::unexpected(sc.error());
        if (*sc < 300 || *sc >= 400) return {};
        std::string loc = http->GetResponseHeader("Location");
        if (loc.empty()) {
            ESP_LOGW(TAG, "HTTP %d 但无 Location 头，按最终响应处理", *sc);
            return {};
        }
        if (loc.rfind("//", 0) == 0) {     // scheme-relative（//host/path）：仅补协议头
            loc = "https:" + loc;          // 静态版本源恒为 https；不能拼成 origin//host
        } else if (loc.rfind("http:", 0) == 0) {
            // 对抗审查 P3 加固：TLS 保护的版本源可用 302 把固件下载降级为明文 http
            //（无签名校验=投毒面）——拒绝明文重定向
            ESP_LOGE(TAG, "拒绝明文 http 重定向：%s", loc.c_str());
            return std::unexpected(NetworkError::InvalidArgument());
        } else if (loc.rfind("https:", 0) != 0) {   // 相对路径：按 origin 补全
            size_t sp = url.find("//");
            if (sp == std::string::npos)
                return std::unexpected(NetworkError::InvalidArgument());
            std::string origin = url.substr(0, url.find('/', sp + 2));
            loc = (loc[0] == '/') ? origin + loc : origin + "/" + loc;
        }
        ESP_LOGI(TAG, "HTTP %d → %s", *sc, loc.c_str());
        url = loc;
        http->Close();
        if (auto opened = http->Open(method, url); !opened) return opened;
        if (reheaders) reheaders(http);   // 审查 E-P3：Open 会 headers_.clear()，重放
    }
    return {};   // 跟满 3 跳：按最终响应处理（状态码由调用方判）
}

NetworkResult<> Ota::CheckVersionStatic() {
    current_version_ = esp_app_get_description()->version;
    ESP_LOGI(TAG, "Current version: %s（静态版本源）", current_version_.c_str());

    auto http = SetupHttp();
    std::string url = GetCheckVersionUrl();
    if (auto opened = http->Open("GET", url); !opened) {
        return opened;
    }
    if (auto r = FollowRedirects(http.get(), "GET", url,
                                 [this](Http* h) { ApplyHeaders(h); }); !r) return r;
    auto status_code = http->GetStatusCode();
    if (!status_code) return std::unexpected(status_code.error());
    if (*status_code != 200) {
        ESP_LOGE(TAG, "Failed to fetch version json, status: %d", *status_code);
        return std::unexpected(NetworkError::HttpFailed(*status_code));
    }
    // 版本描述 json 只有几十字节，而 ReadAll 会按 Content-Length 预分配内存：
    // 静态源异常返回超大长度时，开机自动检查路径上 malloc 失败即 abort
    //（本工程 -fno-exceptions）——统一分块循环读 + 64KB 硬顶（审查 E-P3：
    // 此前只拦"声明的"超长，声明 100B 实流 10MB 的 ReadAll 照样把堆吃干）
    constexpr size_t kMaxVersionJson = 64 * 1024;
    std::string data;
    {
        // 审查 E-P3：非 chunked 分支的 ReadAll 按声明长度预分配但实际读取不截断——
        // 声明 100B 却流式发 10MB 时照样把堆吃干。统一走分块循环读+硬顶
        std::string buf(1024, '\0');
        while (data.size() < kMaxVersionJson) {
            auto ret = http->Read(buf.data(), buf.size());
            if (!ret || *ret == 0) break;
            data.append(buf.data(), *ret);
        }
        if (data.size() >= kMaxVersionJson) {
            ESP_LOGE(TAG, "版本源响应异常过大（超 %u KB），拒绝拉取",
                     (unsigned)(kMaxVersionJson / 1024));
            http->Close();
            return std::unexpected(NetworkError::ProtocolError());
        }
    }
    http->Close();

    cJSON *root = cJSON_Parse(data.c_str());
    if (root == NULL) {
        ESP_LOGE(TAG, "Failed to parse version json");
        return std::unexpected(NetworkError::ProtocolError());
    }
    has_new_version_ = false;
    cJSON *firmware = cJSON_GetObjectItem(root, "firmware");
    if (cJSON_IsObject(firmware)) {
        cJSON *version = cJSON_GetObjectItem(firmware, "version");
        cJSON *url = cJSON_GetObjectItem(firmware, "url");
        if (cJSON_IsString(version)) firmware_version_ = version->valuestring;
        if (cJSON_IsString(url)) firmware_url_ = url->valuestring;
        if (cJSON_IsString(version) && cJSON_IsString(url)) {
            // 审查 E-P3：版本 json 直接给 http:// 固件地址=与重定向降级同一投毒面
            //（明文下载可被同网段 ARP 欺骗替换镜像）——与 FollowRedirects 同口径拒绝
            if (firmware_url_.rfind("https:", 0) != 0) {
                ESP_LOGE(TAG, "拒绝非 https 固件地址：%s", firmware_url_.c_str());
                firmware_url_.clear();
                has_new_version_ = false;
                cJSON_Delete(root);
                return std::unexpected(NetworkError::InvalidArgument());
            }
            has_new_version_ = IsNewVersionAvailable(current_version_, firmware_version_);
            if (has_new_version_) {
                ESP_LOGI(TAG, "New version available: %s", firmware_version_.c_str());
            } else {
                ESP_LOGI(TAG, "Current is the latest version");
            }
            cJSON *force = cJSON_GetObjectItem(firmware, "force");
            // force 仅在版本号确实更新（即上面 IsNewVersionAvailable 的判定结果）时
            // 才允许生效：静态源没有服务端状态，做不到"只强一次"——版本相同或更旧
            // 时若仍响应 force，会每次开机都强刷→无限"下载-烧录-重启"循环（P1）。
            // 想对同版本重新强刷，只能发布更高的版本号
            if (cJSON_IsNumber(force) && force->valueint == 1) {
                if (has_new_version_) {
                    ESP_LOGI(TAG, "force=1：版本确实更新，按新版本安装");
                } else {
                    ESP_LOGW(TAG, "force=1 但版本 %s 不高于当前 %s——静态源无法只强一次，忽略 force",
                             firmware_version_.c_str(), current_version_.c_str());
                }
            }
        }
    } else {
        ESP_LOGW(TAG, "No firmware section in version json!");
    }
    cJSON_Delete(root);
    return {};
}

NetworkResult<> Ota::CheckVersion() {
    auto& board = Board::GetInstance();
    auto app_desc = esp_app_get_description();

    // Check if there is a new firmware version available
    current_version_ = app_desc->version;
    ESP_LOGI(TAG, "Current version: %s", current_version_.c_str());

    std::string url = GetCheckVersionUrl();
    if (url.length() < 10) {
        ESP_LOGE(TAG, "Check version URL is not properly set");
        return std::unexpected(NetworkError::InvalidArgument());
    }
    // 静态版本源分流：URL 以 .json 结尾 = 无服务端逻辑的静态托管（2026-12-21）
    if (url.length() >= 5 && url.compare(url.size() - 5, 5, ".json") == 0) {
        return CheckVersionStatic();
    }

    auto http = SetupHttp();

    std::string data = board.GetSystemInfoJson();
    std::string method = data.length() > 0 ? "POST" : "GET";
    http->SetContent(std::move(data));

    if (auto opened = http->Open(method, url); !opened) {
        ESP_LOGE(TAG, "Failed to open HTTP connection: %s", opened.error().ToString().c_str());
        return opened;
    }

    auto status_code = http->GetStatusCode();
    if (!status_code) {
        ESP_LOGE(TAG, "Failed to read HTTP status: %s", status_code.error().ToString().c_str());
        return std::unexpected(status_code.error());
    }
    if (*status_code != 200) {
        ESP_LOGE(TAG, "Failed to check version, status code: %d", *status_code);
        return std::unexpected(NetworkError::HttpFailed(*status_code));
    }

    data = http->ReadAll();
    http->Close();

    // Response: { "firmware": { "version": "1.0.0", "url": "http://" } }
    // Parse the JSON response and check if the version is newer
    // If it is, set has_new_version_ to true and store the new version and URL
    
    cJSON *root = cJSON_Parse(data.c_str());
    if (root == NULL) {
        ESP_LOGE(TAG, "Failed to parse JSON response");
        return std::unexpected(NetworkError::ProtocolError());
    }

    has_activation_code_ = false;
    has_activation_challenge_ = false;
    cJSON *activation = cJSON_GetObjectItem(root, "activation");
    if (cJSON_IsObject(activation)) {
        cJSON* message = cJSON_GetObjectItem(activation, "message");
        if (cJSON_IsString(message)) {
            activation_message_ = message->valuestring;
        }
        cJSON* code = cJSON_GetObjectItem(activation, "code");
        if (cJSON_IsString(code)) {
            activation_code_ = code->valuestring;
            has_activation_code_ = true;
        }
        cJSON* challenge = cJSON_GetObjectItem(activation, "challenge");
        if (cJSON_IsString(challenge)) {
            activation_challenge_ = challenge->valuestring;
            has_activation_challenge_ = true;
        }
        cJSON* timeout_ms = cJSON_GetObjectItem(activation, "timeout_ms");
        if (cJSON_IsNumber(timeout_ms)) {
            activation_timeout_ms_ = timeout_ms->valueint;
        }
    }

    has_mqtt_config_ = false;
    cJSON *mqtt = cJSON_GetObjectItem(root, "mqtt");
    if (cJSON_IsObject(mqtt)) {
        Settings settings("mqtt", true);
        cJSON *item = NULL;
        cJSON_ArrayForEach(item, mqtt) {
            if (cJSON_IsString(item)) {
                if (settings.GetString(item->string) != item->valuestring) {
                    settings.SetString(item->string, item->valuestring);
                }
            } else if (cJSON_IsNumber(item)) {
                if (settings.GetInt(item->string) != item->valueint) {
                    settings.SetInt(item->string, item->valueint);
                }
            }
        }
        has_mqtt_config_ = true;
    } else {
        ESP_LOGI(TAG, "No mqtt section found !");
    }

    has_websocket_config_ = false;
    cJSON *websocket = cJSON_GetObjectItem(root, "websocket");
    if (cJSON_IsObject(websocket)) {
        Settings settings("websocket", true);
        cJSON *item = NULL;
        cJSON_ArrayForEach(item, websocket) {
            if (cJSON_IsString(item)) {
                if (settings.GetString(item->string) != item->valuestring) {
                    settings.SetString(item->string, item->valuestring);
                }
            } else if (cJSON_IsNumber(item)) {
                if (settings.GetInt(item->string) != item->valueint) {
                    settings.SetInt(item->string, item->valueint);
                }
            }
        }
        has_websocket_config_ = true;
    } else {
        ESP_LOGI(TAG, "No websocket section found!");
    }

    has_server_time_ = false;
    cJSON *server_time = cJSON_GetObjectItem(root, "server_time");
    if (cJSON_IsObject(server_time)) {
        cJSON *timestamp = cJSON_GetObjectItem(server_time, "timestamp");
        cJSON *timezone_offset = cJSON_GetObjectItem(server_time, "timezone_offset");
        
        if (cJSON_IsNumber(timestamp)) {
            // 设置系统时间
            struct timeval tv;
            double ts = timestamp->valuedouble;
            
            // 如果有时区偏移，计算本地时间
            if (cJSON_IsNumber(timezone_offset)) {
                ts += (timezone_offset->valueint * 60 * 1000); // 转换分钟为毫秒
            }
            
            tv.tv_sec = (time_t)(ts / 1000);  // 转换毫秒为秒
            tv.tv_usec = (suseconds_t)((long long)ts % 1000) * 1000;  // 剩余的毫秒转换为微秒
            settimeofday(&tv, NULL);
            has_server_time_ = true;
        }
    } else {
        ESP_LOGW(TAG, "No server_time section found!");
    }

    has_new_version_ = false;
    cJSON *firmware = cJSON_GetObjectItem(root, "firmware");
    if (cJSON_IsObject(firmware)) {
        cJSON *version = cJSON_GetObjectItem(firmware, "version");
        if (cJSON_IsString(version)) {
            firmware_version_ = version->valuestring;
        }
        cJSON *url = cJSON_GetObjectItem(firmware, "url");
        if (cJSON_IsString(url)) {
            firmware_url_ = url->valuestring;
        }

        if (cJSON_IsString(version) && cJSON_IsString(url)) {
            // Check if the version is newer, for example, 0.1.0 is newer than 0.0.1
            has_new_version_ = IsNewVersionAvailable(current_version_, firmware_version_);
            if (has_new_version_) {
                ESP_LOGI(TAG, "New version available: %s", firmware_version_.c_str());
            } else {
                ESP_LOGI(TAG, "Current is the latest version");
            }
            // If the force flag is set to 1, the given version is forced to be installed
            cJSON *force = cJSON_GetObjectItem(firmware, "force");
            if (cJSON_IsNumber(force) && force->valueint == 1) {
                has_new_version_ = true;
            }
        }
    } else {
        ESP_LOGW(TAG, "No firmware section found!");
    }

    cJSON_Delete(root);
    return {};
}

void Ota::MarkCurrentVersionValid() {
    auto partition = esp_ota_get_running_partition();
    if (strcmp(partition->label, "factory") == 0) {
        ESP_LOGI(TAG, "Running from factory partition, skipping");
        return;
    }

    ESP_LOGI(TAG, "Running partition: %s", partition->label);
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(partition, &state) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get state of partition");
        return;
    }

    if (state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGI(TAG, "Marking firmware as valid");
        esp_ota_mark_app_valid_cancel_rollback();
    }
}

bool Ota::Upgrade(const std::string& firmware_url, std::function<void(int progress, size_t speed)> callback) {
    ESP_LOGI(TAG, "Upgrading firmware from %s", firmware_url.c_str());
    esp_ota_handle_t update_handle = 0;
    auto update_partition = esp_ota_get_next_update_partition(NULL);
    if (update_partition == NULL) {
        ESP_LOGE(TAG, "Failed to get update partition");
        return false;
    }

    ESP_LOGI(TAG, "Writing to partition %s at offset 0x%lx", update_partition->label, update_partition->address);
    bool image_header_checked = false;
    std::string image_header;

    auto network = Board::GetInstance().GetNetwork();
    auto http = network->CreateHttp(0);
    std::string url = firmware_url;
    if (auto opened = http->Open("GET", url); !opened) {
        ESP_LOGE(TAG, "Failed to open HTTP connection: %s", opened.error().ToString().c_str());
        return false;
    }
    // Gitee raw 等静态源 302→签名 CDN：手动跟随（自研 HTTP 栈不自动跟，2026-12-21）
    if (auto r = FollowRedirects(http.get(), "GET", url); !r) {
        ESP_LOGE(TAG, "Failed to follow redirect: %s", r.error().ToString().c_str());
        return false;
    }

    auto status_code = http->GetStatusCode();
    if (!status_code) {
        ESP_LOGE(TAG, "Failed to read HTTP status: %s", status_code.error().ToString().c_str());
        return false;
    }
    if (*status_code != 200) {
        ESP_LOGE(TAG, "Failed to get firmware, status code: %d", *status_code);
        return false;
    }

    size_t content_length = http->GetBodyLength();
    bool size_known = content_length > 0;
    // CDN 节点对同一文件会间歇返回 chunked（无 Content-Length，2026-12-22 实测把
    // 2.7.2 设备挡在升级循环里）。读循环本身透明兼容，只需把总量上限与进度基准
    // 改用分区槽大小；esp_ota_end 的镜像完整性校验兜底不完整数据
    const size_t expect_total = size_known ? content_length : update_partition->size;
    if (!size_known) {
        ESP_LOGW(TAG, "响应无 content-length（chunked），按分区槽 %u B 为上限流式下载",
                 (unsigned)expect_total);
    }

    // 16KB 缓冲放 PSRAM（2026-12-22）：4KB 内部堆缓冲实测 ~60KB/s（每 TLS 往返
    // 一小片的读取粒度瓶颈），粒度×4 后 ~200KB/s 级；PSRAM 失败退回 4KB 内部堆
    constexpr size_t PAGE_SIZE_BIG = 16384;
    constexpr size_t PAGE_SIZE_SMALL = 4096;
    size_t page_size = PAGE_SIZE_BIG;
    char* buffer = (char*)heap_caps_malloc(PAGE_SIZE_BIG, MALLOC_CAP_SPIRAM);
    if (buffer == nullptr) {
        page_size = PAGE_SIZE_SMALL;
        buffer = (char*)heap_caps_malloc(PAGE_SIZE_SMALL, MALLOC_CAP_INTERNAL);
    }
    if (buffer == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate buffer");
        return false;
    }

    size_t buffer_offset = 0;  // Current data size in buffer
    size_t total_read = 0, recent_read = 0;
    auto last_calc_time = esp_timer_get_time();
    while (true) {
        auto ret = http->Read(buffer + buffer_offset, page_size - buffer_offset);
        if (!ret) {
            ESP_LOGE(TAG, "Failed to read HTTP data: %s", ret.error().ToString().c_str());
            // 对抗审查 P2：读错误路径必须 abort 释放 ota_ops 条目——否则分区被
            // 句柄钉死，重启前所有 OTA 恒 ESP_ERR_OTA_PARTITION_CONFLICT
            if (update_handle) esp_ota_abort(update_handle);
            heap_caps_free(buffer);
            return false;
        }
        int n = *ret;

        // Calculate speed and progress every second
        recent_read += n;
        total_read += n;
        buffer_offset += n;
        if (esp_timer_get_time() - last_calc_time >= 1000000 || n == 0) {
            size_t progress = expect_total ? total_read * 100 / expect_total : 0;
            if (progress > 100) progress = 100;
            ESP_LOGI(TAG, "Progress: %u%% (%u/%u), Speed: %uB/s", progress, total_read, (unsigned)expect_total, recent_read);
            if (callback) {
                callback(progress, recent_read);
            }
            last_calc_time = esp_timer_get_time();
            recent_read = 0;
        }

        if (!image_header_checked) {
            image_header.append(buffer, buffer_offset);
            if (image_header.size() >= sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t)) {
                esp_app_desc_t new_app_info;
                memcpy(&new_app_info, image_header.data() + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t), sizeof(esp_app_desc_t));

                if (esp_ota_begin(update_partition, OTA_WITH_SEQUENTIAL_WRITES, &update_handle)) {
                    // begin 失败时句柄无效，不能再对它 abort（仅在 begin 成功后的
                    // 失败路径才允许 esp_ota_abort）
                    ESP_LOGE(TAG, "Failed to begin OTA");
                    heap_caps_free(buffer);
                    return false;
                }

                image_header_checked = true;
                std::string().swap(image_header);
            }
        }

        // Write to flash when buffer is full (4KB) or it's the last chunk
        if (total_read > expect_total) {
            // 上限保护：chunked/异常响应写爆分区槽前中止（update_handle 仅在
            // begin 成功后有效，未 begin 时不能 abort）
            ESP_LOGE(TAG, "下载数据超分区槽上限（%u B），中止升级", (unsigned)expect_total);
            if (update_handle) esp_ota_abort(update_handle);
            heap_caps_free(buffer);
            return false;
        }
        bool is_last_chunk = (n == 0);
        if (buffer_offset == page_size || (is_last_chunk && buffer_offset > 0)) {
            auto err = esp_ota_write(update_handle, buffer, buffer_offset);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Failed to write OTA data: %s", esp_err_to_name(err));
                esp_ota_abort(update_handle);
                heap_caps_free(buffer);
                return false;
            }

            buffer_offset = 0;
        }

        if (is_last_chunk) {
            break;
        }
    }
    if (!image_header_checked) {
        // 对抗审查 P3：chunked 放行后若收到 200+空/极短体（不足镜像头），走到这里
        // 时 update_handle 仍为 0——干净退出而非对 0 句柄 write/end（IDF 返回干净
        // 错误不崩溃，但日志误导）
        heap_caps_free(buffer);
        ESP_LOGE(TAG, "响应体不足镜像头（%uB），升级中止", (unsigned)total_read);
        return false;
    }
    http->Close();
    heap_caps_free(buffer);

    esp_err_t err = esp_ota_end(update_handle);
    if (err != ESP_OK) {
        if (err == ESP_ERR_OTA_VALIDATE_FAILED) {
            ESP_LOGE(TAG, "Image validation failed, image is corrupted");
        } else {
            ESP_LOGE(TAG, "Failed to end OTA: %s", esp_err_to_name(err));
        }
        return false;
    }

    err = esp_ota_set_boot_partition(update_partition);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set boot partition: %s", esp_err_to_name(err));
        return false;
    }

    ESP_LOGI(TAG, "Firmware upgrade successful");
    return true;
}

bool Ota::StartUpgrade(std::function<void(int progress, size_t speed)> callback) {
    return Upgrade(firmware_url_, callback);
}


// Versions are compared as dot-separated decimal numbers. Parsing must never throw: exceptions are
// disabled in this project, so a malformed string from the server would otherwise terminate the
// firmware instead of being reported as an error.
std::expected<std::vector<int>, std::string> Ota::ParseVersion(const std::string& version) {
    std::vector<int> version_numbers;
    size_t start = 0;

    while (true) {
        size_t end = version.find('.', start);
        std::string segment =
            version.substr(start, end == std::string::npos ? std::string::npos : end - start);

        int value = 0;
        auto [ptr, ec] = std::from_chars(segment.data(), segment.data() + segment.size(), value);
        if (segment.empty() || ec != std::errc() || ptr != segment.data() + segment.size()) {
            return std::unexpected("invalid version segment \"" + segment + "\"");
        }
        version_numbers.push_back(value);

        if (end == std::string::npos) {
            return version_numbers;
        }
        start = end + 1;
    }
}

bool Ota::IsNewVersionAvailable(const std::string& currentVersion, const std::string& newVersion) {
    auto current = ParseVersion(currentVersion);
    if (!current) {
        ESP_LOGW(TAG, "版本段非数字，拒绝比较：当前版本 \"%s\"（%s）", currentVersion.c_str(),
                 current.error().c_str());
        return false;
    }

    auto newer = ParseVersion(newVersion);
    if (!newer) {
        // Never report an update we cannot compare, otherwise a malformed version string would
        // trigger a firmware downgrade or an endless upgrade loop.
        ESP_LOGW(TAG, "版本段非数字，拒绝比较：远端版本 \"%s\"（%s）", newVersion.c_str(),
                 newer.error().c_str());
        return false;
    }

    // 段数不等按补零归一（"2.7" ≡ "2.7.0"）：原实现把段数更多的一方当更新，
    // 同版本会被误判"有新版"而反复升级
    size_t n = std::max(current->size(), newer->size());
    for (size_t i = 0; i < n; ++i) {
        int c = i < current->size() ? (*current)[i] : 0;
        int v = i < newer->size() ? (*newer)[i] : 0;
        if (v > c) {
            return true;
        } else if (v < c) {
            return false;
        }
    }

    return false;
}

std::string Ota::GetActivationPayload() {
    if (!has_serial_number_) {
        return "{}";
    }

    std::string hmac_hex;
#ifdef SOC_HMAC_SUPPORTED
    uint8_t hmac_result[32]; // SHA-256 输出为32字节
    
    // 使用Key0计算HMAC
    esp_err_t ret = esp_hmac_calculate(HMAC_KEY0, (uint8_t*)activation_challenge_.data(), activation_challenge_.size(), hmac_result);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "HMAC calculation failed: %s", esp_err_to_name(ret));
        return "{}";
    }

    for (size_t i = 0; i < sizeof(hmac_result); i++) {
        char buffer[3];
        sprintf(buffer, "%02x", hmac_result[i]);
        hmac_hex += buffer;
    }
#endif

    cJSON *payload = cJSON_CreateObject();
    cJSON_AddStringToObject(payload, "algorithm", "hmac-sha256");
    cJSON_AddStringToObject(payload, "serial_number", serial_number_.c_str());
    cJSON_AddStringToObject(payload, "challenge", activation_challenge_.c_str());
    cJSON_AddStringToObject(payload, "hmac", hmac_hex.c_str());
    auto json_str = cJSON_PrintUnformatted(payload);
    std::string json(json_str);
    cJSON_free(json_str);
    cJSON_Delete(payload);

    ESP_LOGI(TAG, "Activation payload: %s", json.c_str());
    return json;
}

esp_err_t Ota::Activate() {
    if (!has_activation_challenge_) {
        ESP_LOGW(TAG, "No activation challenge found");
        return ESP_FAIL;
    }

    std::string url = GetCheckVersionUrl();
    if (url.back() != '/') {
        url += "/activate";
    } else {
        url += "activate";
    }

    auto http = SetupHttp();

    std::string data = GetActivationPayload();
    http->SetContent(std::move(data));

    if (auto opened = http->Open("POST", url); !opened) {
        ESP_LOGE(TAG, "Failed to open HTTP connection: %s", opened.error().ToString().c_str());
        return ESP_FAIL;
    }

    auto status_code = http->GetStatusCode();
    if (!status_code) {
        ESP_LOGE(TAG, "Failed to read HTTP status: %s", status_code.error().ToString().c_str());
        return ESP_FAIL;
    }
    if (*status_code == 202) {
        return ESP_ERR_TIMEOUT;
    }
    if (*status_code != 200) {
        ESP_LOGE(TAG, "Failed to activate, code: %d, body: %s", *status_code, http->ReadAll().c_str());
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Activation successful");
    return ESP_OK;
}
