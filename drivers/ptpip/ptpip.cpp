#include "ptpip.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>

namespace {
enum : uint32_t {
    INIT_CMD_REQ = 1, INIT_CMD_ACK = 2, INIT_EVENT_REQ = 3, INIT_EVENT_ACK = 4, INIT_FAIL = 5,
    CMD_REQUEST = 6, CMD_RESPONSE = 7, START_DATA = 9, DATA = 10, END_DATA = 12,
};
const uint16_t PORT = 15740;
const int TIMEOUT_S = 15;

void put32(std::vector<uint8_t>& b, uint32_t v) { for (int i = 0; i < 4; i++) b.push_back(v >> (8 * i)); }
void put16(std::vector<uint8_t>& b, uint16_t v) { b.push_back(v); b.push_back(v >> 8); }
uint32_t get32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }  // LE hosts only (Mac arm64, ESP32)
uint16_t get16(const uint8_t* p) { uint16_t v; memcpy(&v, p, 2); return v; }

bool recv_all(int fd, uint8_t* p, size_t n) {
    while (n) {
        ssize_t r = ::recv(fd, p, n, 0);
        if (r <= 0) return false;
        p += r; n -= r;
    }
    return true;
}
}  // namespace

int PtpIp::dial(const std::string& ip) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { error = "socket() failed"; return -1; }
    timeval tv{TIMEOUT_S, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(PORT);
    if (inet_pton(AF_INET, ip.c_str(), &a.sin_addr) != 1) { error = "bad ip " + ip; ::close(fd); return -1; }
    // ponytail: blocking connect, can hang ~75 s on an unreachable host; non-blocking + select if it matters
    if (::connect(fd, (sockaddr*)&a, sizeof a) != 0) { error = "connect to " + ip + " failed"; ::close(fd); return -1; }
    return fd;
}

bool PtpIp::send_pkt(int fd, uint32_t type, const std::vector<uint8_t>& body) {
    std::vector<uint8_t> b;
    put32(b, 8 + body.size());
    put32(b, type);
    b.insert(b.end(), body.begin(), body.end());
    if (::send(fd, b.data(), b.size(), 0) != (ssize_t)b.size()) { error = "send failed"; return false; }
    return true;
}

bool PtpIp::recv_pkt(int fd, uint32_t& type, std::vector<uint8_t>& body) {
    uint8_t h[8];
    if (!recv_all(fd, h, 8)) { error = "connection closed by camera"; return false; }
    uint32_t len = get32(h);
    type = get32(h + 4);
    if (len < 8) { error = "bad packet length"; return false; }
    if (len - 8 > PTPIP_MAX_DATA) {  // too big to hold: drain it so the session stays in step
        uint8_t junk[1024];
        for (size_t left = len - 8; left;) {
            size_t n = left < sizeof junk ? left : sizeof junk;
            if (!recv_all(fd, junk, n)) { error = "connection closed by camera"; return false; }
            left -= n;
        }
        body.clear();
        dropped_ = len;
        return true;
    }
    body.resize(len - 8);
    if (!recv_all(fd, body.data(), body.size())) { error = "connection closed by camera"; return false; }
    return true;
}

bool PtpIp::open(const std::string& ip, const uint8_t guid[16], const std::string& name) {
    close();
    error.clear();
    if ((cmd_ = dial(ip)) < 0) return false;

    std::vector<uint8_t> b(guid, guid + 16);
    for (char c : name) put16(b, (uint8_t)c);  // UTF-16LE, ASCII names only
    put16(b, 0);
    put32(b, 0x00010000);  // protocol version 1.0
    uint32_t type;
    std::vector<uint8_t> r;
    if (!send_pkt(cmd_, INIT_CMD_REQ, b) || !recv_pkt(cmd_, type, r)) { close(); return false; }
    if (type == INIT_FAIL) {
        uint32_t reason = r.size() >= 4 ? get32(r.data()) : 0;
        error = reason == 1 ? "camera rejected us: not paired (run pairing on the camera)"
                            : "camera refused connection, reason " + std::to_string(reason) +
                                  " (busy? power-cycle the camera)";
        close();
        return false;
    }
    if (type != INIT_CMD_ACK || r.size() < 4) { error = "unexpected init reply"; close(); return false; }
    uint32_t conn = get32(r.data());

    if ((ev_ = dial(ip)) < 0) { close(); return false; }
    std::vector<uint8_t> e;
    put32(e, conn);
    if (!send_pkt(ev_, INIT_EVENT_REQ, e) || !recv_pkt(ev_, type, r) || type != INIT_EVENT_ACK) {
        if (error.empty()) error = "event channel refused";
        close();
        return false;
    }
    uint16_t rc = op(0x1002, {1});  // OpenSession
    if (rc != 0x2001) { if (error.empty()) error = "OpenSession rc=" + std::to_string(rc); close(); return false; }
    session_ = true;
    return true;
}

void PtpIp::close() {
    if (session_ && cmd_ >= 0) op(0x1003);  // CloseSession
    session_ = false;
    if (cmd_ >= 0) ::close(cmd_);
    if (ev_ >= 0) ::close(ev_);
    cmd_ = ev_ = -1;
}

uint16_t PtpIp::op(uint16_t code, const std::vector<uint32_t>& params,
                   const std::vector<uint8_t>* data_out, std::vector<uint8_t>* data_in) {
    if (cmd_ < 0) { error = "not connected"; return 0; }
    // Drain the event channel: unread events would fill the TCP window over a long session.
    // ponytail: events are dropped, we poll properties instead; parse them if polling gets too slow
    uint8_t junk[512];
    while (ev_ >= 0 && ::recv(ev_, junk, sizeof junk, MSG_DONTWAIT) > 0) {}
    tid_++;
    std::vector<uint8_t> b;
    put32(b, data_out ? 2 : 1);  // data phase: 1 = none / data-in, 2 = data-out
    put16(b, code);
    put32(b, tid_);
    for (uint32_t p : params) put32(b, p);
    if (!send_pkt(cmd_, CMD_REQUEST, b)) return 0;
    if (data_out) {
        std::vector<uint8_t> s;
        put32(s, tid_);
        put32(s, data_out->size());
        put32(s, 0);  // u64 total length, high half
        std::vector<uint8_t> d;
        put32(d, tid_);
        d.insert(d.end(), data_out->begin(), data_out->end());
        if (!send_pkt(cmd_, START_DATA, s) || !send_pkt(cmd_, END_DATA, d)) return 0;
    }
    if (data_in) data_in->clear();
    dropped_ = 0;
    for (;;) {
        uint32_t type;
        std::vector<uint8_t> r;
        if (!recv_pkt(cmd_, type, r)) return 0;
        if ((type == DATA || type == END_DATA) && data_in && r.size() >= 4) {
            if (data_in->size() + r.size() > PTPIP_MAX_DATA) {
                dropped_ = data_in->size() + r.size();
                data_in->clear();
            } else if (data_in->empty()) {  // one packet is the usual case: no second copy
                r.erase(r.begin(), r.begin() + 4);
                data_in->swap(r);
            } else {
                data_in->insert(data_in->end(), r.begin() + 4, r.end());
            }
        } else if (type == CMD_RESPONSE && r.size() >= 2) {
            if (!dropped_) return get16(r.data());
            if (data_in) data_in->clear();
            error = "data too big for memory (" + std::to_string(dropped_ / 1024) + " KB)";
            return 0;
        }
        // START_DATA and anything else: nothing to keep
    }
}
