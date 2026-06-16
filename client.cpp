#include "mqtt.hpp"

#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <iostream>
#include <map>
#include <netdb.h>
#include <string>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <sys/types.h>

namespace {

bool running = true;
constexpr auto RETRANSMIT_AFTER = std::chrono::seconds(5);

enum class PublishState {
    WaitPuback,
    WaitPubrec,
    WaitPubcomp,
};

struct PendingPublish {
    std::string topic;
    std::string payload;
    uint8_t qos = 0;
    uint16_t packet_id = 0;
    PublishState state = PublishState::WaitPuback;
    std::chrono::steady_clock::time_point next_retry {};
};

void on_signal(int) {
    running = false;
}

void add_epoll_fd(int epoll_fd, int fd) {
    epoll_event event {};
    event.events = EPOLLIN | EPOLLERR | EPOLLHUP;
    event.data.fd = fd;
    if (::epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &event) < 0) {
        throw std::runtime_error(std::string("epoll_ctl add: ") + std::strerror(errno));
    }
}

void disarm_timer(int timer_fd) {
    itimerspec spec {};
    if (::timerfd_settime(timer_fd, 0, &spec, nullptr) < 0) {
        throw std::runtime_error(std::string("timerfd_settime disarm: ") + std::strerror(errno));
    }
}

void arm_timer_at(int timer_fd, std::chrono::steady_clock::time_point deadline) {
    const auto now = std::chrono::steady_clock::now();
    auto delay = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now);
    if (delay <= std::chrono::nanoseconds::zero()) {
        delay = std::chrono::nanoseconds(1);
    }

    itimerspec spec {};
    spec.it_value.tv_sec = delay.count() / 1000000000LL;
    spec.it_value.tv_nsec = delay.count() % 1000000000LL;
    if (::timerfd_settime(timer_fd, 0, &spec, nullptr) < 0) {
        throw std::runtime_error(std::string("timerfd_settime arm: ") + std::strerror(errno));
    }
}

void refresh_retry_timer(int timer_fd, const std::map<uint16_t, PendingPublish>& pending) {
    if (pending.empty()) {
        disarm_timer(timer_fd);
        return;
    }

    auto next = pending.begin()->second.next_retry;
    for (const auto& [packet_id, message] : pending) {
        (void)packet_id;
        if (message.next_retry < next) {
            next = message.next_retry;
        }
    }
    arm_timer_at(timer_fd, next);
}

bool send_pending_publish(int fd, PendingPublish& message, bool dup) {
    bool ok = false;
    if (message.state == PublishState::WaitPubcomp) {
        ok = mqtt::send_all(fd, mqtt::make_pubrel(message.packet_id, dup));
    } else {
        ok = mqtt::send_all(fd, mqtt::make_publish(message.topic, message.payload,
                                                   message.qos, message.packet_id, dup));
    }
    if (ok) {
        message.next_retry = std::chrono::steady_clock::now() + RETRANSMIT_AFTER;
    }
    return ok;
}

int connect_to(const std::string& host, const std::string& port) {
    addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    addrinfo* result = nullptr;
    const int rc = ::getaddrinfo(host.c_str(), port.c_str(), &hints, &result);
    if (rc != 0) {
        throw std::runtime_error(std::string("getaddrinfo: ") + gai_strerror(rc));
    }

    int fd = -1;
    for (addrinfo* p = result; p != nullptr; p = p->ai_next) {
        fd = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0) {
            continue;
        }
        if (::connect(fd, p->ai_addr, p->ai_addrlen) == 0) {
            break;
        }
        ::close(fd);
        fd = -1;
    }

    ::freeaddrinfo(result);

    if (fd < 0) {
        throw std::runtime_error("connect failed");
    }
    return fd;
}

std::string make_client_id() {
    return "mini-mqtt-" + std::to_string(::getpid());
}

void expect_connack(int fd, std::vector<uint8_t>& in) {
    uint8_t buf[512];

    while (true) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) {
            throw std::runtime_error("connection closed while waiting for CONNACK");
        }
        in.insert(in.end(), buf, buf + n);
        mqtt::Packet packet;
        if (!mqtt::try_decode(in, packet)) {
            continue;
        }
        if ((packet.header >> 4) != mqtt::CONNACK || packet.body.size() != 2 || packet.body[1] != 0) {
            throw std::runtime_error("broker refused connection");
        }
        return;
    }
}

void usage(const char* argv0) {
    std::cerr
        << "usage:\n"
        << "  " << argv0 << " pub <host> <port> <topic> <payload> [qos] [client_id] [clean]\n"
        << "  " << argv0 << " pubmulti <host> <port> <topic> <qos> <payload> [payload...]\n"
        << "  " << argv0 << " sub <host> <port> <topic> [qos] [client_id] [clean]\n"
        << "clean: 1 means clean session, 0 means persistent session\n";
}

uint8_t parse_qos(const char* value) {
    const int qos = std::stoi(value);
    if (qos < 0 || qos > 2) {
        throw std::runtime_error("QoS must be 0, 1, or 2");
    }
    return static_cast<uint8_t>(qos);
}

bool parse_clean(const char* value) {
    const std::string text = value;
    if (text == "1" || text == "true" || text == "clean") {
        return true;
    }
    if (text == "0" || text == "false" || text == "persistent") {
        return false;
    }
    throw std::runtime_error("clean must be 1/0, true/false, or clean/persistent");
}

void wait_for_publish_acks(int fd, std::vector<uint8_t>& in,
                           std::map<uint16_t, PendingPublish>& pending) {
    if (pending.empty()) {
        return;
    }
    const int epoll_fd = ::epoll_create1(0);
    if (epoll_fd < 0) {
        throw std::runtime_error(std::string("epoll_create1: ") + std::strerror(errno));
    }
    add_epoll_fd(epoll_fd, fd);

    const int timer_fd = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (timer_fd < 0) {
        ::close(epoll_fd);
        throw std::runtime_error(std::string("timerfd_create: ") + std::strerror(errno));
    }
    add_epoll_fd(epoll_fd, timer_fd);
    refresh_retry_timer(timer_fd, pending);

    while (running && !pending.empty()) {
        mqtt::Packet packet;
        while (mqtt::try_decode(in, packet)) {
            const uint8_t type = packet.header >> 4;
            if (type != mqtt::PUBACK && type != mqtt::PUBREC && type != mqtt::PUBCOMP) {
                continue;
            }

            const uint16_t ack_id = mqtt::parse_packet_id(packet);
            auto it = pending.find(ack_id);
            if (it == pending.end()) {
                continue;
            }

            if (it->second.state == PublishState::WaitPuback && type == mqtt::PUBACK) {
                pending.erase(it);
                refresh_retry_timer(timer_fd, pending);
                continue;
            }
            if (it->second.state == PublishState::WaitPubrec && type == mqtt::PUBREC) {
                if (!mqtt::send_all(fd, mqtt::make_pubrel(ack_id))) {
                    ::close(timer_fd);
                    ::close(epoll_fd);
                    throw std::runtime_error("failed to send PUBREL");
                }
                it->second.state = PublishState::WaitPubcomp;
                it->second.next_retry = std::chrono::steady_clock::now() + RETRANSMIT_AFTER;
                refresh_retry_timer(timer_fd, pending);
                continue;
            }
            if (it->second.state == PublishState::WaitPubcomp && type == mqtt::PUBCOMP) {
                pending.erase(it);
                refresh_retry_timer(timer_fd, pending);
            }
        }
        if (pending.empty()) {
            break;
        }

        epoll_event events[2];
        const int ready = ::epoll_wait(epoll_fd, events, 2, -1);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            ::close(timer_fd);
            ::close(epoll_fd);
            throw std::runtime_error(std::string("epoll_wait: ") + std::strerror(errno));
        }

        for (int i = 0; i < ready; ++i) {
            if (events[i].data.fd == fd && (events[i].events & (EPOLLIN | EPOLLHUP | EPOLLERR))) {
                uint8_t buf[4096];
                const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
                if (n <= 0) {
                    ::close(timer_fd);
                    ::close(epoll_fd);
                    throw std::runtime_error("connection closed while waiting for publish ACK");
                }
                in.insert(in.end(), buf, buf + n);
            } else if (events[i].data.fd == timer_fd) {
                uint64_t expirations = 0;
                while (::read(timer_fd, &expirations, sizeof(expirations)) > 0) {
                }
                const auto now = std::chrono::steady_clock::now();
                for (auto& [packet_id, message] : pending) {
                    (void)packet_id;
                    if (message.next_retry <= now && !send_pending_publish(fd, message, true)) {
                        ::close(timer_fd);
                        ::close(epoll_fd);
                        throw std::runtime_error("failed to retransmit publish flow");
                    }
                }
                refresh_retry_timer(timer_fd, pending);
            }
        }
    }

    ::close(timer_fd);
    ::close(epoll_fd);
    if (!pending.empty()) {
        throw std::runtime_error("interrupted while waiting for publish ACK");
    }
}

void publish_once(const std::string& host, const std::string& port,
                  const std::string& topic, const std::string& payload,
                  uint8_t qos, const std::string& client_id, bool clean_session) {
    const int fd = connect_to(host, port);
    std::vector<uint8_t> in;
    if (!mqtt::send_all(fd, mqtt::make_connect(client_id, 60, clean_session))) {
        throw std::runtime_error("failed to send CONNECT");
    }
    expect_connack(fd, in);
    std::map<uint16_t, PendingPublish> pending;
    const uint16_t packet_id = qos == 0 ? 0 : 1;
    if (!mqtt::send_all(fd, mqtt::make_publish(topic, payload, qos, packet_id))) {
        throw std::runtime_error("failed to send PUBLISH");
    }
    if (qos > 0) {
        PendingPublish message;
        message.topic = topic;
        message.payload = payload;
        message.qos = qos;
        message.packet_id = packet_id;
        message.state = qos == 1 ? PublishState::WaitPuback : PublishState::WaitPubrec;
        message.next_retry = std::chrono::steady_clock::now() + RETRANSMIT_AFTER;
        pending[packet_id] = message;
    }
    wait_for_publish_acks(fd, in, pending);
    mqtt::send_all(fd, mqtt::make_disconnect());
    ::close(fd);
}

void publish_many(const std::string& host, const std::string& port, const std::string& topic,
                  uint8_t qos, const std::vector<std::string>& payloads) {
    const int fd = connect_to(host, port);
    std::vector<uint8_t> in;
    if (!mqtt::send_all(fd, mqtt::make_connect(make_client_id()))) {
        throw std::runtime_error("failed to send CONNECT");
    }
    expect_connack(fd, in);

    std::map<uint16_t, PendingPublish> pending;
    uint16_t next_packet_id = 1;
    for (const auto& payload : payloads) {
        const uint16_t packet_id = qos == 0 ? 0 : next_packet_id++;
        if (!mqtt::send_all(fd, mqtt::make_publish(topic, payload, qos, packet_id))) {
            throw std::runtime_error("failed to send PUBLISH");
        }
        if (qos > 0) {
            PendingPublish message;
            message.topic = topic;
            message.payload = payload;
            message.qos = qos;
            message.packet_id = packet_id;
            message.state = qos == 1 ? PublishState::WaitPuback : PublishState::WaitPubrec;
            message.next_retry = std::chrono::steady_clock::now() + RETRANSMIT_AFTER;
            pending[packet_id] = message;
        }
    }

    wait_for_publish_acks(fd, in, pending);
    mqtt::send_all(fd, mqtt::make_disconnect());
    ::close(fd);
}

void subscribe_loop(const std::string& host, const std::string& port, const std::string& topic,
                    uint8_t qos, const std::string& client_id, bool clean_session) {
    const int fd = connect_to(host, port);
    std::vector<uint8_t> in;
    if (!mqtt::send_all(fd, mqtt::make_connect(client_id, 60, clean_session))) {
        throw std::runtime_error("failed to send CONNECT");
    }
    expect_connack(fd, in);
    if (!mqtt::send_all(fd, mqtt::make_subscribe(1, topic, qos))) {
        throw std::runtime_error("failed to send SUBSCRIBE");
    }

    const int epoll_fd = ::epoll_create1(0);
    if (epoll_fd < 0) {
        throw std::runtime_error(std::string("epoll_create1: ") + std::strerror(errno));
    }
    add_epoll_fd(epoll_fd, fd);

    std::map<uint16_t, mqtt::PublishMessage> pending_qos2;
    auto next_ping = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    std::cerr << "subscribed to " << topic
              << " qos=" << static_cast<int>(qos)
              << " client_id=" << client_id
              << " clean=" << (clean_session ? "true" : "false") << "\n";

    while (running) {
        epoll_event event {};
        const int rc = ::epoll_wait(epoll_fd, &event, 1, 1000);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            ::close(epoll_fd);
            throw std::runtime_error(std::string("epoll_wait: ") + std::strerror(errno));
        }

        if (rc > 0 && (event.events & (EPOLLIN | EPOLLHUP | EPOLLERR))) {
            uint8_t buf[4096];
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) {
                ::close(epoll_fd);
                throw std::runtime_error("broker disconnected");
            }
            in.insert(in.end(), buf, buf + n);

        }

        mqtt::Packet packet;
        while (mqtt::try_decode(in, packet)) {
            const uint8_t type = packet.header >> 4;
            if (type == mqtt::SUBACK) {
                continue;
            }
            if (type == mqtt::PINGRESP) {
                continue;
            }
            if (type == mqtt::PUBLISH) {
                const mqtt::PublishMessage message = mqtt::parse_publish(packet);
                if (message.qos == 0) {
                    std::cout << message.topic << " " << message.payload << "\n";
                } else if (message.qos == 1) {
                    std::cout << message.topic << " " << message.payload << "\n";
                    mqtt::send_all(fd, mqtt::make_puback(message.packet_id));
                } else {
                    pending_qos2[message.packet_id] = message;
                    mqtt::send_all(fd, mqtt::make_pubrec(message.packet_id));
                }
                continue;
            }
            if (type == mqtt::PUBREL) {
                const uint16_t packet_id = mqtt::parse_packet_id(packet);
                auto pending = pending_qos2.find(packet_id);
                if (pending != pending_qos2.end()) {
                    std::cout << pending->second.topic << " " << pending->second.payload << "\n";
                    pending_qos2.erase(pending);
                }
                mqtt::send_all(fd, mqtt::make_pubcomp(packet_id));
            }
        }

        const auto now = std::chrono::steady_clock::now();
        if (now >= next_ping) {
            if (!mqtt::send_all(fd, mqtt::make_pingreq())) {
                throw std::runtime_error("failed to send PINGREQ");
            }
            next_ping = now + std::chrono::seconds(30);
        }
    }

    ::close(epoll_fd);
    mqtt::send_all(fd, mqtt::make_disconnect());
    ::close(fd);
}

} // namespace

int main(int argc, char** argv) {
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    try {
        if (argc < 2) {
            usage(argv[0]);
            return 2;
        }

        const std::string mode = argv[1];
        if (mode == "pub") {
            if (argc < 6 || argc > 9) {
                usage(argv[0]);
                return 2;
            }
            const uint8_t qos = argc >= 7 ? parse_qos(argv[6]) : 0;
            const std::string client_id = argc >= 8 ? argv[7] : make_client_id();
            const bool clean_session = argc >= 9 ? parse_clean(argv[8]) : true;
            publish_once(argv[2], argv[3], argv[4], argv[5], qos, client_id, clean_session);
            return 0;
        }
        if (mode == "pubmulti") {
            if (argc < 7) {
                usage(argv[0]);
                return 2;
            }
            const uint8_t qos = parse_qos(argv[5]);
            std::vector<std::string> payloads;
            for (int i = 6; i < argc; ++i) {
                payloads.emplace_back(argv[i]);
            }
            publish_many(argv[2], argv[3], argv[4], qos, payloads);
            return 0;
        }
        if (mode == "sub") {
            if (argc < 5 || argc > 8) {
                usage(argv[0]);
                return 2;
            }
            const uint8_t qos = argc >= 6 ? parse_qos(argv[5]) : 0;
            const std::string client_id = argc >= 7 ? argv[6] : make_client_id();
            const bool clean_session = argc >= 8 ? parse_clean(argv[7]) : true;
            subscribe_loop(argv[2], argv[3], argv[4], qos, client_id, clean_session);
            return 0;
        }

        usage(argv[0]);
        return 2;
    } catch (const std::exception& e) {
        std::cerr << "mqtt_client: " << e.what() << "\n";
        return 1;
    }
}
