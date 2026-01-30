#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

#include <thread>
#include <atomic>
#include <mutex>
#include <cstring>
#include <cerrno>

#include <stdexcept>
#include "raylib.h"
#include "vec.h"
#include "quat.h"
#include "array.h"

class gamePadClass {
public:
    // ✅ 建议：网络包使用纯 POD，避免对齐/ABI 问题
    #pragma pack(push, 1)
    struct UdpPacket {
        float lx, ly, lz;   // left stick
        float rx, ry, rz;   // right stick
        uint64_t timestamp_ms;
    };
    #pragma pack(pop)

    vec3 leftstick;
    vec3 rightstick;

    enum gamepadType{
        keyboard    = 0,
        joystick    = 1,
        udprecevier = 2,
    };

    enum gamepadStick{
        GAMEPAD_STICK_LEFT,
        GAMEPAD_STICK_RIGHT,
    };

    int joystickID;
    bool is_udp_enable = false;
    const float deadzone = 0.2f;

private:
    // ===== UDP 相关成员 =====
    int udp_sock_ = -1;
    sockaddr_in bind_addr_{};

    std::thread udp_thread_;
    std::atomic<bool> udp_running_{false};

    std::mutex udp_mutex_;
    UdpPacket latest_pkt_{};
    bool has_udp_pkt_ = false;

public:
    gamePadClass(const int stickID = 0,
                 const bool udp_enable = false,
                 const int port = 7003,
                 const char upd_addr[] = "127.0.0.1")
    {
        joystickID = stickID;

        char *paddb = LoadFileText("./resources/gamecontrollerdb.txt");
        if (paddb) {
            int added = SetGamepadMappings(paddb);
            TraceLog(LOG_INFO, "mappings added: %d", added);
            UnloadFileText(paddb);
        } else {
            TraceLog(LOG_WARNING, "failed to load gamecontrollerdb.txt");
        }

        // ===== 配置 UDP 通信，并创建 UDP 接收线程 =====
        if (udp_enable) {
            setup_udp_receiver(port, upd_addr);
            is_udp_enable = true;
            printf("UDP receiver started on port %d\n", port);
        }
    }

    ~gamePadClass() {
        stop_udp_receiver();
    }

    void gamepadUpdate()
    {
        // 清除旧数据
        leftstick  = vec3(0.0f, 0.0f, 0.0f);
        rightstick = vec3(0.0f, 0.0f, 0.0f);

        // 获取控制器输入
        if (is_udp_enable) {
            // 取最新 UDP 数据（线程安全）
            UdpPacket pkt{};
            {
                std::lock_guard<std::mutex> lk(udp_mutex_);
                if (has_udp_pkt_) {
                    pkt = latest_pkt_;
                    leftstick = vec3(pkt.lx, pkt.ly, pkt.lz);
                    rightstick = vec3(pkt.rx, pkt.ry, pkt.rz);
                }
            }
        }
        else if (IsGamepadAvailable(joystickID)) {
            leftstick  = gamepad_get_stick(GAMEPAD_STICK_LEFT);
            rightstick = gamepad_get_stick(GAMEPAD_STICK_RIGHT);
        }

        // 键盘兜底（当手柄/UDP都没输入）
        if ((length(leftstick) < 0.01f) && (length(rightstick) < 0.01f))
        {
            if (IsKeyDown(KEY_W)) leftstick.z += 1.0f; // 前进
            if (IsKeyDown(KEY_S)) leftstick.z -= 1.0f; // 后退
            if (IsKeyDown(KEY_A)) leftstick.x += 1.0f;
            if (IsKeyDown(KEY_D)) leftstick.x -= 1.0f;
            if (length(leftstick) > 0.01f) {
                leftstick = normalize(leftstick);
            }

            if (IsKeyDown(KEY_Q)) rightstick.x += 1.0f; // 左转
            if (IsKeyDown(KEY_E)) rightstick.x -= 1.0f; // 右转
            if (length(rightstick) > 0.01f) {
                rightstick = normalize(rightstick);
            }
        }
    }

    vec3 gamepad_get_stick(int stick, const float deadzone = 0.2f)
    {
        float gamepadx = GetGamepadAxisMovement(
            joystickID,
            stick == GAMEPAD_STICK_LEFT ? GAMEPAD_AXIS_LEFT_X : GAMEPAD_AXIS_RIGHT_X);

        float gamepady = GetGamepadAxisMovement(
            joystickID,
            stick == GAMEPAD_STICK_LEFT ? GAMEPAD_AXIS_LEFT_Y : GAMEPAD_AXIS_RIGHT_Y);

        float gamepadmag = sqrtf(gamepadx*gamepadx + gamepady*gamepady);

        if (gamepadmag > deadzone)
        {
            float gamepaddirx = gamepadx / gamepadmag;
            float gamepaddiry = gamepady / gamepadmag;
            float gamepadclippedmag = gamepadmag > 1.0f ? 1.0f : gamepadmag*gamepadmag;
            gamepadx = gamepaddirx * gamepadclippedmag;
            gamepady = gamepaddiry * gamepadclippedmag;
        }
        else
        {
            gamepadx = 0.0f;
            gamepady = 0.0f;
        }

        return vec3(gamepadx, 0.0f, gamepady);
    }

private:
    void setup_udp_receiver(int port, const char* bind_ip)
    {
        // 1) socket
        udp_sock_ = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (udp_sock_ < 0) {
            throw std::runtime_error("UDP socket() failed");
        }

        // 2) reuseaddr
        int yes = 1;
        ::setsockopt(udp_sock_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

        // 3) bind
        std::memset(&bind_addr_, 0, sizeof(bind_addr_));
        bind_addr_.sin_family = AF_INET;
        bind_addr_.sin_port   = htons((uint16_t)port);

        // 你传进来的 upd_addr：如果你想“只接收某个网卡/IP”，就 bind 到它
        // 若想接收所有网卡，建议传 "0.0.0.0"
        if (bind_ip && std::strlen(bind_ip) > 0) {
            if (::inet_pton(AF_INET, bind_ip, &bind_addr_.sin_addr) != 1) {
                ::close(udp_sock_);
                udp_sock_ = -1;
                throw std::runtime_error("inet_pton() failed for bind ip");
            }
        } else {
            bind_addr_.sin_addr.s_addr = htonl(INADDR_ANY);
        }

        if (::bind(udp_sock_, (sockaddr*)&bind_addr_, sizeof(bind_addr_)) < 0) {
            ::close(udp_sock_);
            udp_sock_ = -1;
            throw std::runtime_error("UDP bind() failed");
        }

        // 4) start thread
        udp_running_.store(true);
        udp_thread_ = std::thread([this] { this->udp_recv_loop(); });

        TraceLog(LOG_INFO, "UDP receiver started on %s:%d",
                 (bind_ip && std::strlen(bind_ip) ? bind_ip : "0.0.0.0"),
                 port);
    }

    void stop_udp_receiver()
    {
        if (!udp_running_.load()) return;

        udp_running_.store(false);

        // 关闭 socket 让 recvfrom 立刻返回，线程就能退出
        if (udp_sock_ >= 0) {
            ::shutdown(udp_sock_, SHUT_RDWR);
            ::close(udp_sock_);
            udp_sock_ = -1;
        }

        if (udp_thread_.joinable()) {
            udp_thread_.join();
        }

        TraceLog(LOG_INFO, "UDP receiver stopped");
    }

    void udp_recv_loop()
    {
        // recvfrom 阻塞接收最新包
        while (udp_running_.load())
        {
            UdpPacket pkt{};
            sockaddr_in src{};
            socklen_t srclen = sizeof(src);

            ssize_t n = ::recvfrom(
                udp_sock_,
                &pkt,
                sizeof(pkt),
                0,
                (sockaddr*)&src,
                &srclen
            );

            if (!udp_running_.load()) break;

            if (n < 0) {
                // socket 被 shutdown/close 后通常会报错/返回 -1，直接退出即可
                if (errno == EINTR) continue;
                // 其它错误：你可以选择继续 or 打日志
                continue;
            }

            if ((size_t)n != sizeof(pkt)) {
                // 收到的包大小不对，丢弃
                continue;
            }

            // 写入“最新包”
            {
                std::lock_guard<std::mutex> lk(udp_mutex_);
                latest_pkt_ = pkt;
                has_udp_pkt_ = true;
            }
        }
    }
};
