#ifndef MINI_MQTT_HPP
#define MINI_MQTT_HPP

#include <arpa/inet.h>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace mqtt {

enum PacketType : uint8_t {
    CONNECT = 1,
    CONNACK = 2,
    PUBLISH = 3,
    PUBACK = 4,
    PUBREC = 5,
    PUBREL = 6,
    PUBCOMP = 7,
    SUBSCRIBE = 8,
    SUBACK = 9,
    PINGREQ = 12,
    PINGRESP = 13,
    DISCONNECT = 14,
};

struct Packet {
    uint8_t header = 0;
    std::vector<uint8_t> body;
};

inline void append_u16(std::vector<uint8_t>& out, uint16_t value) {
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xff));
    out.push_back(static_cast<uint8_t>(value & 0xff));
}

inline uint16_t read_u16(const std::vector<uint8_t>& data, size_t& pos) {
    if (pos + 2 > data.size()) {
        throw std::runtime_error("malformed MQTT packet");
    }
    uint16_t value = static_cast<uint16_t>((data[pos] << 8) | data[pos + 1]);
    pos += 2;
    return value;
}

inline void append_string(std::vector<uint8_t>& out, const std::string& value) {
    if (value.size() > 65535) {
        throw std::runtime_error("MQTT string is too long");
    }
    append_u16(out, static_cast<uint16_t>(value.size()));
    out.insert(out.end(), value.begin(), value.end());
}

inline std::string read_string(const std::vector<uint8_t>& data, size_t& pos) {
    const uint16_t len = read_u16(data, pos);
    if (pos + len > data.size()) {
        throw std::runtime_error("malformed MQTT string");
    }
    std::string value(reinterpret_cast<const char*>(&data[pos]), len);
    pos += len;
    return value;
}

inline void append_remaining_length(std::vector<uint8_t>& out, size_t length) {
    do {
        uint8_t byte = static_cast<uint8_t>(length % 128);
        length /= 128;
        if (length > 0) {
            byte |= 0x80;
        }
        out.push_back(byte);
    } while (length > 0);
}

inline std::vector<uint8_t> encode(uint8_t header, const std::vector<uint8_t>& body) {
    std::vector<uint8_t> out;
    out.reserve(1 + 4 + body.size());
    out.push_back(header);
    append_remaining_length(out, body.size());
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

inline bool try_decode(std::vector<uint8_t>& buffer, Packet& packet) {
    if (buffer.size() < 2) {
        return false;
    }

    size_t multiplier = 1;
    size_t value = 0;
    size_t pos = 1;
    uint8_t encoded = 0;

    do {
        if (pos >= buffer.size()) {
            return false;
        }
        encoded = buffer[pos++];
        value += (encoded & 127) * multiplier;
        multiplier *= 128;
        if (multiplier > 128 * 128 * 128 * 128) {
            throw std::runtime_error("invalid MQTT remaining length");
        }
    } while ((encoded & 128) != 0);

    if (buffer.size() < pos + value) {
        return false;
    }

    packet.header = buffer[0];
    packet.body.assign(buffer.begin() + static_cast<long>(pos),
                       buffer.begin() + static_cast<long>(pos + value));
    buffer.erase(buffer.begin(), buffer.begin() + static_cast<long>(pos + value));
    return true;
}

inline bool send_all(int fd, const std::vector<uint8_t>& data) {
    size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

inline std::vector<uint8_t> make_connect(const std::string& client_id, uint16_t keepalive = 60,
                                         bool clean_session = true) {
    std::vector<uint8_t> body;
    append_string(body, "MQTT");
    body.push_back(4);
    body.push_back(clean_session ? 0x02 : 0x00);
    append_u16(body, keepalive);
    append_string(body, client_id);
    return encode(static_cast<uint8_t>(CONNECT << 4), body);
}

inline std::vector<uint8_t> make_connack(uint8_t return_code, bool session_present = false) {
    return encode(static_cast<uint8_t>(CONNACK << 4),
                  {static_cast<uint8_t>(session_present ? 0x01 : 0x00), return_code});
}

struct PublishMessage {
    std::string topic;
    std::string payload;
    uint16_t packet_id = 0;
    uint8_t qos = 0;
    bool dup = false;
    bool retain = false;
};

inline std::vector<uint8_t> make_publish(const std::string& topic, const std::string& payload,
                                         uint8_t qos = 0, uint16_t packet_id = 0,
                                         bool dup = false, bool retain = false) {
    if (qos > 2) {
        throw std::runtime_error("invalid QoS");
    }
    if (qos > 0 && packet_id == 0) {
        throw std::runtime_error("QoS publish requires a packet id");
    }
    std::vector<uint8_t> body;
    append_string(body, topic);
    if (qos > 0) {
        append_u16(body, packet_id);
    }
    body.insert(body.end(), payload.begin(), payload.end());
    uint8_t header = static_cast<uint8_t>(PUBLISH << 4);
    if (dup) {
        header |= 0x08;
    }
    header |= static_cast<uint8_t>((qos & 0x03) << 1);
    if (retain) {
        header |= 0x01;
    }
    return encode(header, body);
}

inline std::vector<uint8_t> make_packet_id_response(PacketType type, uint16_t packet_id, bool dup = false) {
    uint8_t header = static_cast<uint8_t>(type << 4);
    if (type == PUBREL) {
        header |= 0x02;
        if (dup) {
            header |= 0x08;
        }
    }
    std::vector<uint8_t> body;
    append_u16(body, packet_id);
    return encode(header, body);
}

inline std::vector<uint8_t> make_puback(uint16_t packet_id) {
    return make_packet_id_response(PUBACK, packet_id);
}

inline std::vector<uint8_t> make_pubrec(uint16_t packet_id) {
    return make_packet_id_response(PUBREC, packet_id);
}

inline std::vector<uint8_t> make_pubrel(uint16_t packet_id, bool dup = false) {
    return make_packet_id_response(PUBREL, packet_id, dup);
}

inline std::vector<uint8_t> make_pubcomp(uint16_t packet_id) {
    return make_packet_id_response(PUBCOMP, packet_id);
}

inline std::vector<uint8_t> make_subscribe(uint16_t packet_id, const std::string& topic, uint8_t qos = 0) {
    if (qos > 2) {
        throw std::runtime_error("invalid subscription QoS");
    }
    std::vector<uint8_t> body;
    append_u16(body, packet_id);
    append_string(body, topic);
    body.push_back(qos);
    return encode(static_cast<uint8_t>((SUBSCRIBE << 4) | 0x02), body);
}

inline std::vector<uint8_t> make_suback(uint16_t packet_id, uint8_t granted_qos = 0) {
    std::vector<uint8_t> body;
    append_u16(body, packet_id);
    body.push_back(granted_qos);
    return encode(static_cast<uint8_t>(SUBACK << 4), body);
}

inline std::vector<uint8_t> make_pingreq() {
    return encode(static_cast<uint8_t>(PINGREQ << 4), {});
}

inline std::vector<uint8_t> make_pingresp() {
    return encode(static_cast<uint8_t>(PINGRESP << 4), {});
}

inline std::vector<uint8_t> make_disconnect() {
    return encode(static_cast<uint8_t>(DISCONNECT << 4), {});
}

inline uint16_t parse_packet_id(const Packet& packet) {
    size_t pos = 0;
    const uint16_t packet_id = read_u16(packet.body, pos);
    if (pos != packet.body.size()) {
        throw std::runtime_error("malformed packet identifier response");
    }
    return packet_id;
}

inline PublishMessage parse_publish(const Packet& packet) {
    PublishMessage message;
    message.dup = (packet.header & 0x08) != 0;
    message.qos = static_cast<uint8_t>((packet.header >> 1) & 0x03);
    message.retain = (packet.header & 0x01) != 0;
    if (message.qos == 3) {
        throw std::runtime_error("invalid publish QoS");
    }

    size_t pos = 0;
    message.topic = read_string(packet.body, pos);
    if (message.qos > 0) {
        message.packet_id = read_u16(packet.body, pos);
    }
    message.payload.assign(reinterpret_cast<const char*>(packet.body.data() + pos), packet.body.size() - pos);
    return message;
}

inline bool parse_publish(const Packet& packet, std::string& topic, std::string& payload) {
    const PublishMessage message = parse_publish(packet);
    topic = message.topic;
    payload = message.payload;
    return true;
}

} // namespace mqtt

#endif
