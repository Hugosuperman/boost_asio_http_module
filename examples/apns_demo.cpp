// APNs 推送示例（HTTP/2 over TLS，多推送复用同一连接）
//
// 依赖环境变量：
//   APNS_TEAM_ID    Apple Team ID
//   APNS_KEY_ID     .p8 Key ID
//   APNS_P8_FILE    .p8 私钥文件路径
//   APNS_TOPIC      Bundle ID（apns-topic）
//   APNS_SANDBOX    可选，"1" 时使用 api.sandbox.push.apple.com
//
// 用法：
//   APNS_TEAM_ID=... APNS_KEY_ID=... APNS_P8_FILE=AuthKey_XXX.p8 \
//   APNS_TOPIC=com.example.app ./apns_demo <device-token> [device-token...]
#include "apns_client.h"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

using hiredist::apns::ApnsClient;
using hiredist::apns::ApnsConfig;
using hiredist::apns::ApnsNotification;
using hiredist::apns::ApnsResponse;

namespace {

std::string getEnv(const char* name) {
    const char* v = std::getenv(name);
    return v == nullptr ? std::string() : std::string(v);
}

std::string readFile(const std::string& path) {
    std::ifstream in(path.c_str(), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

struct WaitState {
    std::mutex m;
    std::condition_variable cv;
    int remaining = 0;
};

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: apns_demo <device-token> [device-token...]\n");
        return 1;
    }

    ApnsConfig cfg;
    cfg.team_id = getEnv("APNS_TEAM_ID");
    cfg.key_id = getEnv("APNS_KEY_ID");
    cfg.private_key_pem = readFile(getEnv("APNS_P8_FILE"));
    cfg.topic = getEnv("APNS_TOPIC");
    if (getEnv("APNS_SANDBOX") == "1") {
        cfg.host = "api.sandbox.push.apple.com";
    }

    if (cfg.team_id.empty() || cfg.key_id.empty() ||
        cfg.private_key_pem.empty() || cfg.topic.empty()) {
        std::printf("missing APNS_TEAM_ID / APNS_KEY_ID / APNS_P8_FILE / "
                    "APNS_TOPIC\n");
        return 1;
    }

    const std::string payload =
        "{\"aps\":{\"alert\":\"hello from hiredist\",\"sound\":\"default\"}}";

    ApnsClient client;
    client.init(cfg);

    WaitState state;
    state.remaining = argc - 1;

    // 所有推送复用同一条 HTTP/2 连接（由 ApnsClient 内部多路复用）
    for (int i = 1; i < argc; ++i) {
        ApnsNotification note;
        note.device_token = argv[i];
        note.payload = payload;
        note.push_type = "alert";
        note.priority = "10";

        const bool submitted = client.send(note, [&state](const ApnsResponse& r) {
            if (r.ok()) {
                std::printf("[OK] status=%d apns-id=%s\n", r.status,
                            r.apns_id.c_str());
            } else {
                std::printf("[FAIL] status=%d reason=%s error=%s%s\n", r.status,
                            r.reason.c_str(), r.error.c_str(),
                            r.retryable() ? " (retryable)" : "");
                if (!r.body.empty()) {
                    std::printf("       body=%s\n", r.body.c_str());
                }
            }
            std::lock_guard<std::mutex> lk(state.m);
            if (--state.remaining == 0) state.cv.notify_all();
        });

        if (!submitted) {
            std::printf("[FAIL] client not running\n");
            std::lock_guard<std::mutex> lk(state.m);
            if (--state.remaining == 0) state.cv.notify_all();
        }
    }

    {
        std::unique_lock<std::mutex> lk(state.m);
        state.cv.wait_for(lk, std::chrono::seconds(20),
                          [&state] { return state.remaining == 0; });
    }

    std::printf("pending=%zu\n", client.pendingCount());
    client.shutdown();
    return 0;
}
