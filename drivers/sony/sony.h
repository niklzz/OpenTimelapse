#pragma once
// Sony Alpha / ZV over Wi-Fi "PC Remote" (PTP/IP + Sony SDIO extensions).
// Tested: ZV-E10 (gen 1). Camera setup and quirks: docs/cameras/sony-zv-e10.md
#include <array>
#include <map>

#include "../camera.h"
#include "../ptpip/ptpip.h"

struct SonyProp {
    uint16_t type = 0;
    bool writable = false;
    int64_t value = 0;               // numeric properties
    std::string text;                // string properties
    std::vector<int64_t> values;     // enumeration form, if any
};

// Parses the reply of GetAllExtDevicePropInfo (0x9209). Exposed for the offline test.
bool sony_parse_props(const std::vector<uint8_t>& data, std::map<uint16_t, SonyProp>& out, bool protocol3);

class SonyCamera : public Camera {
public:
    SonyCamera(std::string ip, std::array<uint8_t, 16> guid, std::string name = "lapse")
        : ip_(std::move(ip)), guid_(guid), name_(std::move(name)) {}
    ~SonyCamera() override { disconnect(); }

    bool connect() override;
    void disconnect() override { ptp_.close(); }
    int protocol() const { return protocol_; }  // 0x12C = 3.00 (absolute ISO/shutter), 0xC8 = 2.00
    CameraCaps caps() const override;
    bool read(CameraState& s) override;
    bool set_iso(int iso) override;
    bool set_shutter(double seconds) override;
    bool set_aperture(double f) override;
    bool capture(double bulb_s, Frame* out) override;
    bool live_view(std::vector<uint8_t>& jpeg, double zoom = 0, double x = 0.5, double y = 0.5) override;

    // Probing (USB console): any property as listed by the camera, raw writes, the live view JPEG.
    const SonyProp* raw_prop(uint16_t code) {
        auto it = refresh() ? props_.find(code) : props_.end();
        return it == props_.end() ? nullptr : &it->second;
    }
    bool raw_set(uint16_t code, int64_t value, int size, bool press) {
        return control(press ? 0x9207 : 0x9205, code, value, size);
    }
    uint16_t raw_op(uint16_t op, const std::vector<uint32_t>& params, std::vector<uint8_t>& in) {
        return ptp_.op(op, params, nullptr, &in);
    }

private:
    std::string ip_;
    std::array<uint8_t, 16> guid_;
    std::string name_;
    PtpIp ptp_;
    std::map<uint16_t, SonyProp> props_;
    int shutter_sign_ = 1;  // step sign that raises the value; learned on first use
    int iso_sign_ = 1;
    int protocol_ = 0;
    long long connected_at_ = 0;
    uint64_t magnifier_ = 0;  // last focus magnifier value sent
    int settle_ms_ = 700;   // pause between steps; ponytail: tuned on ZV-E10 over Wi-Fi, may differ per model

    bool refresh();
    bool prepare();  // still-photo M + MF, called by connect()
    int64_t prop(uint16_t code, int64_t fallback = -1) const;
    bool control(uint16_t op, uint16_t code, int64_t value, int size);
    bool wait_change(uint16_t code, int64_t old, int timeout_ms);
    bool set_absolute(uint16_t code, int64_t target, const char* what);
    const std::vector<int64_t>* choices(uint16_t code) const;
    bool step_to(uint16_t code, double (*metric)(int64_t), double target, int& sign, const char* what);
    bool fail(const std::string& what);
};
