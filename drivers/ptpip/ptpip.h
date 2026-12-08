#pragma once
// PTP over IP transport (PTP/IP, CIPA DC-005). Vendor-neutral: Sony, Canon and Nikon all speak it,
// only their vendor operations differ. POSIX sockets: builds on macOS/Linux and on ESP-IDF (lwIP).
#include <cstdint>
#include <string>
#include <vector>

// Largest data phase we keep; bigger objects are drained and the op fails. Small boards set it lower.
#ifndef PTPIP_MAX_DATA
#define PTPIP_MAX_DATA (64u * 1024 * 1024)
#endif

class PtpIp {
public:
    ~PtpIp() { close(); }
    // Opens command + event channels and the PTP session. guid identifies us to the camera:
    // cameras that require pairing remember it, so keep it stable per device.
    bool open(const std::string& ip, const uint8_t guid[16], const std::string& name);
    // CloseSession + sockets. Always call: Sony keeps a half-open session and refuses new ones.
    void close();
    bool is_open() const { return cmd_ >= 0; }

    // One PTP operation. Returns the response code (0x2001 = OK) or 0 on transport error (see error).
    uint16_t op(uint16_t code, const std::vector<uint32_t>& params = {},
                const std::vector<uint8_t>* data_out = nullptr, std::vector<uint8_t>* data_in = nullptr);

    std::string error;

private:
    int cmd_ = -1, ev_ = -1;
    uint32_t tid_ = 0;
    bool session_ = false;
    size_t dropped_ = 0;  // size of a data phase too big to keep, 0 = none
    bool send_pkt(int fd, uint32_t type, const std::vector<uint8_t>& body);
    bool recv_pkt(int fd, uint32_t& type, std::vector<uint8_t>& body);
    int dial(const std::string& ip);
};
