#include "mqtt.hpp"

#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <iostream>
#include <map>
#include <netinet/in.h>
#include <string>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <sys/types.h>

namespace {

using Clock = std::chrono::steady_clock;
constexpr auto RETRANSMIT_AFTER = std::chrono::seconds(5);

enum class OutState {
    WaitPuback,
    WaitPubrec,
    WaitPubcomp,
};

struct QueuedPublish {
    std::string topic;
    std::string payload;
    uint8_t qos = 0;
    uint16_t packet_id = 0;
    OutState state = OutState::WaitPuback;
    Clock::time_point next_retry {};
};

struct Session {
    std::string id;
    bool clean_session = true;
    int fd = -1;
    std::map<std::string, uint8_t> subscriptions;
    std::map<uint16_t, QueuedPublish> outgoing;
    std::map<uint16_t, mqtt::PublishMessage> incoming_qos2;
    uint16_t next_packet_id = 1;
};

struct Connection {
    int fd = -1;
    std::string session_id;
    bool connected = false;
    std::vector<uint8_t> in;
};

bool running = true;

void on_signal(int) {
    running = false;
}

void set_nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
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

void arm_timer_at(int timer_fd, Clock::time_point deadline) {
    const auto now = Clock::now();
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

void refresh_retry_timer(int timer_fd, const std::map<std::string, Session>& sessions) {
    bool found = false;
    Clock::time_point next {};
    for (const auto& [id, session] : sessions) {
        (void)id;
        if (session.fd < 0) {
            continue;
        }
        for (const auto& [packet_id, queued] : session.outgoing) {
            (void)packet_id;
            if (!found || queued.next_retry < next) {
                next = queued.next_retry;
                found = true;
            }
        }
    }

    if (found) {
        arm_timer_at(timer_fd, next);
    } else {
        disarm_timer(timer_fd);
    }
}

int listen_on(uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        throw std::runtime_error(std::string("socket: ") + std::strerror(errno));
    }

    int yes = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);

    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        throw std::runtime_error(std::string("bind: ") + std::strerror(errno));
    }
    if (::listen(fd, SOMAXCONN) < 0) {
        throw std::runtime_error(std::string("listen: ") + std::strerror(errno));
    }

    set_nonblocking(fd);
    return fd;
}

bool topic_matches(const std::string& filter, const std::string& topic) {
    size_t f = 0;
    size_t t = 0;

    while (f < filter.size()) {
        if (filter[f] == '#') {
            return f + 1 == filter.size() && (f == 0 || filter[f - 1] == '/');
        }

        const size_t f_next = filter.find('/', f);
        const size_t t_next = topic.find('/', t);
        const std::string f_level = filter.substr(f, f_next == std::string::npos ? f_next : f_next - f);
        const std::string t_level = topic.substr(t, t_next == std::string::npos ? t_next : t_next - t);

        if (t >= topic.size() && !t_level.empty()) {
            return false;
        }
        if (f_level != "+" && f_level != t_level) {
            return false;
        }

        if (f_next == std::string::npos || t_next == std::string::npos) {
            return f_next == std::string::npos && t_next == std::string::npos;
        }
        f = f_next + 1;
        t = t_next + 1;
    }

    return t == topic.size();
}

uint16_t next_packet_id(Session& session) {
    const uint16_t packet_id = session.next_packet_id++;
    if (session.next_packet_id == 0) {
        session.next_packet_id = 1;
    }
    return packet_id;
}

void close_connection(std::map<int, Connection>& connections,
                      std::map<std::string, Session>& sessions,
                      int fd) {
    auto conn_it = connections.find(fd);
    if (conn_it == connections.end()) {
        return;
    }

    std::cerr << "client disconnected fd=" << fd;
    if (!conn_it->second.session_id.empty()) {
        std::cerr << " id=" << conn_it->second.session_id;
    }
    std::cerr << "\n";

    const std::string session_id = conn_it->second.session_id;
    ::close(fd);
    connections.erase(conn_it);

    if (!session_id.empty()) {
        auto session_it = sessions.find(session_id);
        if (session_it != sessions.end() && session_it->second.fd == fd) {
            if (session_it->second.clean_session) {
                sessions.erase(session_it);
            } else {
                session_it->second.fd = -1;
            }
        }
    }
}

bool send_queued(Session& session, QueuedPublish& queued, bool dup) {
    if (session.fd < 0) {
        return true;
    }

    std::vector<uint8_t> packet;
    if (queued.state == OutState::WaitPubcomp) {
        packet = mqtt::make_pubrel(queued.packet_id, dup);
    } else {
        packet = mqtt::make_publish(queued.topic, queued.payload, queued.qos, queued.packet_id, dup);
    }

    if (!mqtt::send_all(session.fd, packet)) {
        return false;
    }
    queued.next_retry = Clock::now() + RETRANSMIT_AFTER;
    return true;
}

void enqueue_publish(Session& session, const std::string& topic,
                     const std::string& payload, uint8_t qos) {
    if (qos == 0) {
        if (session.fd >= 0) {
            mqtt::send_all(session.fd, mqtt::make_publish(topic, payload));
        }
        return;
    }

    QueuedPublish queued;
    queued.topic = topic;
    queued.payload = payload;
    queued.qos = qos;
    queued.packet_id = next_packet_id(session);
    queued.state = qos == 1 ? OutState::WaitPuback : OutState::WaitPubrec;
    session.outgoing[queued.packet_id] = queued;
    auto it = session.outgoing.find(queued.packet_id);
    if (session.fd >= 0) {
        send_queued(session, it->second, false);
    }
}

void resend_due(Session& session, Clock::time_point now) {
    if (session.fd < 0) {
        return;
    }
    for (auto& [packet_id, queued] : session.outgoing) {
        (void)packet_id;
        if (queued.next_retry <= now) {
            send_queued(session, queued, true);
        }
    }
}

void retransmit_due(std::map<int, Connection>& connections,
                    std::map<std::string, Session>& sessions,
                    int timer_fd) {
    uint64_t expirations = 0;
    while (::read(timer_fd, &expirations, sizeof(expirations)) > 0) {
    }

    const auto now = Clock::now();
    for (auto it = sessions.begin(); it != sessions.end(); ++it) {
        const int fd = it->second.fd;
        if (fd >= 0 && !connections.count(fd)) {
            it->second.fd = -1;
        }
        if (it->second.fd >= 0) {
            resend_due(it->second, now);
        }
    }
    refresh_retry_timer(timer_fd, sessions);
}

void broadcast_publish(std::map<std::string, Session>& sessions, const std::string& topic,
                       const std::string& payload, uint8_t incoming_qos) {
    for (auto& [id, session] : sessions) {
        (void)id;
        bool matched = false;
        uint8_t granted_qos = 0;
        for (const auto& [filter, qos] : session.subscriptions) {
            if (topic_matches(filter, topic)) {
                matched = true;
                if (qos > granted_qos) {
                    granted_qos = qos;
                }
            }
        }

        if (!matched) {
            continue;
        }

        const uint8_t outgoing_qos = incoming_qos < granted_qos ? incoming_qos : granted_qos;
        enqueue_publish(session, topic, payload, outgoing_qos);
    }
}

void replay_session(Session& session) {
    for (auto& [packet_id, queued] : session.outgoing) {
        (void)packet_id;
        send_queued(session, queued, true);
    }
}

void handle_connect(std::map<int, Connection>& connections,
                    std::map<std::string, Session>& sessions,
                    Connection& connection,
                    const mqtt::Packet& packet) {
    size_t pos = 0;
    const std::string protocol = mqtt::read_string(packet.body, pos);
    const uint8_t level = packet.body.at(pos++);
    const uint8_t flags = packet.body.at(pos++);
    const bool clean_session = (flags & 0x02) != 0;
    const uint16_t keepalive = mqtt::read_u16(packet.body, pos);
    (void)keepalive;
    std::string client_id = mqtt::read_string(packet.body, pos);

    if (protocol != "MQTT" || level != 4) {
        mqtt::send_all(connection.fd, mqtt::make_connack(0x01));
        throw std::runtime_error("unsupported MQTT protocol");
    }
    if (client_id.empty()) {
        client_id = "anonymous-" + std::to_string(connection.fd);
    }

    const bool session_present = !clean_session && sessions.count(client_id) > 0;

    auto existing = sessions.find(client_id);
    if (existing != sessions.end() && existing->second.fd >= 0 && existing->second.fd != connection.fd) {
        close_connection(connections, sessions, existing->second.fd);
    }

    Session& session = sessions[client_id];
    if (!session_present || clean_session) {
        session = Session {};
        session.id = client_id;
    }
    session.clean_session = clean_session;
    session.fd = connection.fd;

    connection.session_id = client_id;
    connection.connected = true;

    mqtt::send_all(connection.fd, mqtt::make_connack(0x00, session_present));
    std::cerr << "client connected fd=" << connection.fd
              << " id=" << client_id
              << " clean=" << (clean_session ? "true" : "false")
              << " session_present=" << (session_present ? "true" : "false") << "\n";
    replay_session(session);
}

Session& session_for(std::map<std::string, Session>& sessions, const Connection& connection) {
    auto it = sessions.find(connection.session_id);
    if (it == sessions.end()) {
        throw std::runtime_error("packet received before CONNECT");
    }
    return it->second;
}

void handle_subscribe(std::map<std::string, Session>& sessions,
                      const Connection& connection,
                      const mqtt::Packet& packet) {
    Session& session = session_for(sessions, connection);
    size_t pos = 0;
    const uint16_t packet_id = mqtt::read_u16(packet.body, pos);
    uint8_t granted_qos = 0;
    while (pos < packet.body.size()) {
        const std::string topic = mqtt::read_string(packet.body, pos);
        if (pos >= packet.body.size()) {
            throw std::runtime_error("missing requested QoS");
        }
        const uint8_t requested_qos = packet.body[pos++] & 0x03;
        if (requested_qos > 2) {
            throw std::runtime_error("invalid requested QoS");
        }
        session.subscriptions[topic] = requested_qos;
        granted_qos = requested_qos;
        std::cerr << "subscribe fd=" << connection.fd << " topic=" << topic
                  << " qos=" << static_cast<int>(requested_qos) << "\n";
    }
    mqtt::send_all(connection.fd, mqtt::make_suback(packet_id, granted_qos));
}

void handle_publish(std::map<std::string, Session>& sessions,
                    Connection& connection,
                    const mqtt::Packet& packet) {
    Session& session = session_for(sessions, connection);
    const mqtt::PublishMessage message = mqtt::parse_publish(packet);
    std::cerr << "publish topic=" << message.topic
              << " qos=" << static_cast<int>(message.qos)
              << " bytes=" << message.payload.size() << "\n";

    if (message.qos == 0) {
        broadcast_publish(sessions, message.topic, message.payload, message.qos);
        return;
    }
    if (message.qos == 1) {
        broadcast_publish(sessions, message.topic, message.payload, message.qos);
        mqtt::send_all(connection.fd, mqtt::make_puback(message.packet_id));
        return;
    }

    session.incoming_qos2[message.packet_id] = message;
    mqtt::send_all(connection.fd, mqtt::make_pubrec(message.packet_id));
}

bool handle_packet(std::map<int, Connection>& connections,
                   std::map<std::string, Session>& sessions,
                   Connection& connection,
                   const mqtt::Packet& packet) {
    const uint8_t type = packet.header >> 4;

    switch (type) {
    case mqtt::CONNECT:
        handle_connect(connections, sessions, connection, packet);
        return true;
    case mqtt::PUBLISH:
        handle_publish(sessions, connection, packet);
        return true;
    case mqtt::PUBACK: {
        Session& session = session_for(sessions, connection);
        const uint16_t packet_id = mqtt::parse_packet_id(packet);
        session.outgoing.erase(packet_id);
        std::cerr << "puback fd=" << connection.fd << " packet_id=" << packet_id << "\n";
        return true;
    }
    case mqtt::PUBREC: {
        Session& session = session_for(sessions, connection);
        const uint16_t packet_id = mqtt::parse_packet_id(packet);
        auto it = session.outgoing.find(packet_id);
        if (it != session.outgoing.end()) {
            it->second.state = OutState::WaitPubcomp;
            send_queued(session, it->second, false);
        }
        return true;
    }
    case mqtt::PUBREL: {
        Session& session = session_for(sessions, connection);
        const uint16_t packet_id = mqtt::parse_packet_id(packet);
        auto pending = session.incoming_qos2.find(packet_id);
        if (pending != session.incoming_qos2.end()) {
            broadcast_publish(sessions, pending->second.topic, pending->second.payload, pending->second.qos);
            session.incoming_qos2.erase(pending);
        }
        mqtt::send_all(connection.fd, mqtt::make_pubcomp(packet_id));
        return true;
    }
    case mqtt::PUBCOMP: {
        Session& session = session_for(sessions, connection);
        const uint16_t packet_id = mqtt::parse_packet_id(packet);
        session.outgoing.erase(packet_id);
        std::cerr << "pubcomp fd=" << connection.fd << " packet_id=" << packet_id << "\n";
        return true;
    }
    case mqtt::SUBSCRIBE:
        handle_subscribe(sessions, connection, packet);
        return true;
    case mqtt::PINGREQ:
        mqtt::send_all(connection.fd, mqtt::make_pingresp());
        return true;
    case mqtt::DISCONNECT:
        return false;
    default:
        throw std::runtime_error("unsupported packet type " + std::to_string(type));
    }
}

void read_client(std::map<int, Connection>& connections,
                 std::map<std::string, Session>& sessions,
                 int fd) {
    auto it = connections.find(fd);
    if (it == connections.end()) {
        return;
    }

    uint8_t buf[4096];
    bool peer_closed = false;
    while (true) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            it->second.in.insert(it->second.in.end(), buf, buf + n);
            continue;
        }
        if (n == 0) {
            peer_closed = true;
            break;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        close_connection(connections, sessions, fd);
        return;
    }

    try {
        mqtt::Packet packet;
        while (connections.count(fd) && mqtt::try_decode(connections.at(fd).in, packet)) {
            if (!handle_packet(connections, sessions, connections.at(fd), packet)) {
                close_connection(connections, sessions, fd);
                return;
            }
        }
        if (peer_closed && connections.count(fd)) {
            close_connection(connections, sessions, fd);
        }
    } catch (const std::exception& e) {
        std::cerr << "protocol error fd=" << fd << ": " << e.what() << "\n";
        close_connection(connections, sessions, fd);
    }
}

} // namespace

int main(int argc, char** argv) {
    const uint16_t port = argc > 1 ? static_cast<uint16_t>(std::stoi(argv[1])) : 1883;

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    try {
        const int server_fd = listen_on(port);
        const int epoll_fd = ::epoll_create1(0);
        if (epoll_fd < 0) {
            throw std::runtime_error(std::string("epoll_create1: ") + std::strerror(errno));
        }
        add_epoll_fd(epoll_fd, server_fd);
        const int timer_fd = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (timer_fd < 0) {
            throw std::runtime_error(std::string("timerfd_create: ") + std::strerror(errno));
        }
        add_epoll_fd(epoll_fd, timer_fd);

        std::map<int, Connection> connections;
        std::map<std::string, Session> sessions;
        std::cerr << "mqtt_server listening on 0.0.0.0:" << port << "\n";

        while (running) {
            epoll_event events[64];
            const int ready = ::epoll_wait(epoll_fd, events, 64, -1);
            if (ready < 0) {
                if (errno == EINTR) {
                    continue;
                }
                throw std::runtime_error(std::string("epoll_wait: ") + std::strerror(errno));
            }

            for (int i = 0; i < ready; ++i) {
                const int fd = events[i].data.fd;
                if (fd == server_fd) {
                    while (true) {
                        sockaddr_in peer {};
                        socklen_t len = sizeof(peer);
                        const int client_fd = ::accept(server_fd, reinterpret_cast<sockaddr*>(&peer), &len);
                        if (client_fd < 0) {
                            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                                break;
                            }
                            throw std::runtime_error(std::string("accept: ") + std::strerror(errno));
                        }
                        set_nonblocking(client_fd);
                        add_epoll_fd(epoll_fd, client_fd);
                        Connection connection;
                        connection.fd = client_fd;
                        connections.emplace(client_fd, std::move(connection));
                        std::cerr << "accepted fd=" << client_fd << "\n";
                    }
                } else if (fd == timer_fd) {
                    retransmit_due(connections, sessions, timer_fd);
                } else if (events[i].events & (EPOLLIN | EPOLLHUP | EPOLLERR)) {
                    read_client(connections, sessions, fd);
                }
            }

            refresh_retry_timer(timer_fd, sessions);
        }

        for (const auto& [fd, connection] : connections) {
            (void)connection;
            ::close(fd);
        }
        ::close(timer_fd);
        ::close(epoll_fd);
        ::close(server_fd);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "mqtt_server: " << e.what() << "\n";
        return 1;
    }
}
