#pragma once
// Camera driver interface: the only thing the timelapse core knows about a camera.
// To support another camera, implement this class in drivers/<name>/ (see README).
// Camera quirks (stepping, delays, reconnect rules) stay inside the driver.
#include <cstdint>
#include <string>
#include <vector>

// What the driver can do. The core hides modes the camera can't support
// (no frame -> no auto exposure / holy grail, only plain interval shooting).
struct CameraCaps {
    bool set_iso = false;
    bool set_shutter = false;
    bool bulb = false;         // capture() honours bulb_s when shutter is Bulb
    bool frame = false;        // capture() can return a small JPEG for analysis
    bool focus = false;        // lens focus drive (not in the interface yet)
    bool clock = false;        // can set the camera clock (not in the interface yet)
};

struct CameraState {
    double shutter_s = -1;     // exposure time; 0 = Bulb; -1 = unknown
    int iso = -1;              // 0 = Auto; -1 = unknown
    double aperture = -1;      // f-number; -1 = unknown
    int battery_pct = -1;
    long shots_left = -1;      // free space on card, in shots
    bool manual_mode = false;  // exposure program M
    bool manual_focus = false;
    bool raw = false;          // RAW is written to the card
    bool overheating = false;
    std::vector<int> iso_values;  // settable ISO values, as the camera reports them
    std::vector<double> apertures;  // settable f-numbers (lens dependent); empty = fixed / unknown
};

struct Frame {
    std::vector<uint8_t> jpeg; // reduced-size JPEG of the last shot (camera keeps the original on card)
    double busy_s = -1;        // shutter press to image ready; ~2x the exposure means long exposure NR is on
};

class Camera {
public:
    virtual ~Camera() = default;
    virtual bool connect() = 0;
    virtual void disconnect() = 0;   // must always close the session cleanly
    virtual CameraCaps caps() const = 0;
    virtual bool read(CameraState& s) = 0;
    virtual bool set_iso(int iso) = 0;
    virtual bool set_shutter(double seconds) = 0;  // 0 = Bulb
    virtual bool set_aperture(double f) = 0;        // nearest f-number the lens offers
    // Takes one shot. bulb_s is used when the shutter is Bulb. out may be null.
    virtual bool capture(double bulb_s, Frame* out) = 0;
    // Live view JPEG for framing and focusing by hand. zoom > 1 magnifies around (x, y), fractions of the frame,
    // as close to zoom as the camera allows; 0 = whole frame.
    virtual bool live_view(std::vector<uint8_t>& /*jpeg*/, double /*zoom*/ = 0, double /*x*/ = 0.5, double /*y*/ = 0.5) {
        error_ = "no live view on this camera";
        return false;
    }
    const std::string& error() const { return error_; }

protected:
    std::string error_;
};
