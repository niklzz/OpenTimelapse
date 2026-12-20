// ESP32-S3 firmware, step 2: the box is a Wi-Fi access point; the camera and a phone join it.
// Phone: http://192.168.4.1 -- camera state, ISO, shutter, test shot; the page also sets the box clock.
// Captive portal: every DNS name resolves to the box and unknown URLs redirect to the page, so phones open it
// on their own after joining the Wi-Fi (iOS: "Log in to network" sheet).
// Timelapse: the box shoots on its own (lapse task); the phone only starts, stops and watches. It survives a reboot.
// USB console (same actions): info | iso <N|auto> | shutter <1/250|10|bulb> | aperture <f> | capture [bulb_s] | clients |
// camera <mac|none> | lapse [<interval_s> <frames> [bulb_s] | stop] | place [lat,lon|none] | frame | mem
#include <sys/socket.h>
#include <sys/time.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>

#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_http_server.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_netif_net_stack.h"
#include "lwip/etharp.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "rom/tjpgd.h"
#include "exposure.h"
#include "sony/sony.h"

static const char* AP_SSID = "OpenTimelapse";
// ponytail: fixed test password in a public repo; per-device password (from MAC) before anyone else uses it
static const char* AP_PASS = "00000001";

// ---- who is on the network ----
// The camera is the client whose MAC the user picked on the page (kept in NVS, survives IP changes);
// until one is picked, the newest client that never opened the web page.
struct Client { uint8_t mac[6]; uint32_t ip; bool browser; };
static std::mutex g_clients_mx;  // guards g_clients and g_cam_mac
static std::vector<Client> g_clients;
static uint8_t g_cam_mac[6];
static bool g_cam_mac_set = false;

static void forget(const uint8_t* mac) {
    for (size_t i = 0; i < g_clients.size(); i++)
        if (!memcmp(g_clients[i].mac, mac, 6)) g_clients.erase(g_clients.begin() + i--);
}

// A client is known from the moment it joins the Wi-Fi. Its IP comes from DHCP, or from ARP: a camera that
// rejoins after the box rebooted keeps its old address and never asks DHCP again (seen on the ZV-E10).
static void on_client_join(void*, esp_event_base_t, int32_t, void* data) {
    auto* e = (wifi_event_ap_staconnected_t*)data;
    std::lock_guard<std::mutex> l(g_clients_mx);
    forget(e->mac);
    Client c{};
    memcpy(c.mac, e->mac, 6);
    g_clients.push_back(c);
}

static void on_client_ip(void*, esp_event_base_t, int32_t, void* data) {
    auto* e = (ip_event_assigned_ip_to_client_t*)data;
    std::lock_guard<std::mutex> l(g_clients_mx);
    bool known = false;
    for (auto& c : g_clients) if (!memcmp(c.mac, e->mac, 6)) c.ip = e->ip.addr, known = true;
    if (!known) {
        Client c{};
        memcpy(c.mac, e->mac, 6);
        c.ip = e->ip.addr;
        g_clients.push_back(c);
    }
    printf("\nclient " IPSTR " joined\n", IP2STR(&e->ip));
}

static esp_netif_t* g_ap;
// ponytail: asks .2-.21 only; DHCP hands out addresses from .2 up and the AP takes at most 4 clients
static esp_err_t arp_ask(void*) {  // runs in the lwIP thread
    auto* n = (struct netif*)esp_netif_get_netif_impl(g_ap);
    for (int i = 2; i <= 21; i++) {
        ip4_addr_t a;
        IP4_ADDR(&a, 192, 168, 4, i);
        etharp_request(n, &a);
    }
    return ESP_OK;
}

static esp_err_t arp_read(void*) {  // runs in the lwIP thread
    std::lock_guard<std::mutex> l(g_clients_mx);
    for (size_t i = 0; i < ARP_TABLE_SIZE; i++) {
        ip4_addr_t* ip;
        struct netif* n;
        struct eth_addr* mac;
        if (!etharp_get_entry(i, &ip, &n, &mac)) continue;
        for (auto& c : g_clients) if (!c.ip && !memcmp(c.mac, mac->addr, 6)) c.ip = ip->addr;
    }
    return ESP_OK;
}

static void find_missing_ips() {  // at most every 2 s; blocks ~300 ms when someone has no IP yet
    static TickType_t last = 0;
    static bool tried = false;
    {
        std::lock_guard<std::mutex> l(g_clients_mx);
        bool missing = false;
        for (auto& c : g_clients) missing |= !c.ip;
        if (!missing || (tried && xTaskGetTickCount() - last < pdMS_TO_TICKS(2000))) return;
        last = xTaskGetTickCount();
        tried = true;
    }
    esp_netif_tcpip_exec(arp_ask, nullptr);
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_netif_tcpip_exec(arp_read, nullptr);
}

static void on_client_left(void*, esp_event_base_t, int32_t, void* data) {
    std::lock_guard<std::mutex> l(g_clients_mx);
    forget(((wifi_event_ap_stadisconnected_t*)data)->mac);
}

static void mark_browser(uint32_t ip) {
    std::lock_guard<std::mutex> l(g_clients_mx);
    for (auto& c : g_clients) if (c.ip == ip) c.browser = true;
}

static uint32_t camera_ip_locked() {  // 0 = none
    for (auto it = g_clients.rbegin(); it != g_clients.rend(); ++it)
        if (it->ip && (g_cam_mac_set ? !memcmp(it->mac, g_cam_mac, 6) : !it->browser)) return it->ip;
    return 0;
}

static uint32_t camera_ip() {
    find_missing_ips();
    std::lock_guard<std::mutex> l(g_clients_mx);
    return camera_ip_locked();
}

static std::string mac_str(const uint8_t* m) {
    char b[18];
    snprintf(b, sizeof b, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
    return b;
}

static void load_camera_mac() {
    nvs_handle_t h;
    if (nvs_open("lapse", NVS_READONLY, &h) != ESP_OK) return;
    size_t n = 6;
    g_cam_mac_set = nvs_get_blob(h, "cam_mac", g_cam_mac, &n) == ESP_OK && n == 6;
    nvs_close(h);
}

// mac: 12 hex digits, separators ignored; "none" or empty = forget, go back to guessing
static bool save_camera_mac(const char* mac) {
    if (!strcmp(mac, "none")) mac = "";
    uint8_t m[6];
    int nib = 0;
    for (const char* p = mac; *p && nib <= 12; p++) {
        int d = isdigit((unsigned char)*p) ? *p - '0' : isxdigit((unsigned char)*p) ? (tolower(*p) - 'a' + 10) : -1;
        if (d < 0) continue;
        if (nib < 12) m[nib / 2] = uint8_t(nib % 2 ? (m[nib / 2] | d) : d << 4);
        nib++;
    }
    if (nib != 0 && nib != 12) return false;
    nvs_handle_t h;
    if (nvs_open("lapse", NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t r = nib ? nvs_set_blob(h, "cam_mac", m, 6) : nvs_erase_key(h, "cam_mac");
    if (r == ESP_ERR_NVS_NOT_FOUND) r = ESP_OK;
    if (r == ESP_OK) r = nvs_commit(h);
    nvs_close(h);
    if (r != ESP_OK) return false;
    std::lock_guard<std::mutex> l(g_clients_mx);
    g_cam_mac_set = nib != 0;
    if (nib) memcpy(g_cam_mac, m, 6);
    return true;
}

// me: IP of the asking browser, to mark "this phone"
static std::string clients_json(uint32_t me) {
    find_missing_ips();
    std::lock_guard<std::mutex> l(g_clients_mx);
    uint32_t cam = camera_ip_locked();
    std::string j = "{\"ok\":true,\"picked\":";
    j += g_cam_mac_set ? "\"" + mac_str(g_cam_mac) + "\"" : "null";
    j += ",\"clients\":[";
    bool first = true;
    for (auto& c : g_clients) {
        char b[120];
        snprintf(b, sizeof b, "%s{\"mac\":\"%s\",\"ip\":\"" IPSTR "\",\"me\":%d,\"camera\":%d}", first ? "" : ",",
                 mac_str(c.mac).c_str(), IP2STR((esp_ip4_addr_t*)&c.ip), c.ip == me, c.ip == cam);
        j += b;
        first = false;
    }
    return j + "]}";
}

static void start_ap() {
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t* ap = g_ap = esp_netif_create_default_wifi_ap();
    // DHCP option 114 (RFC 8910): newer iOS/Android open the portal from it without probing
    static char portal[] = "http://192.168.4.1";
    esp_netif_dhcps_stop(ap);
    ESP_ERROR_CHECK(esp_netif_dhcps_option(ap, ESP_NETIF_OP_SET, ESP_NETIF_CAPTIVEPORTAL_URI, portal, strlen(portal)));
    esp_netif_dhcps_start(ap);
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, on_client_join, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ASSIGNED_IP_TO_CLIENT, on_client_ip, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED, on_client_left, nullptr));
    wifi_config_t wc{};
    strcpy((char*)wc.ap.ssid, AP_SSID);
    wc.ap.ssid_len = strlen(AP_SSID);
    strcpy((char*)wc.ap.password, AP_PASS);
    wc.ap.channel = 6;
    wc.ap.max_connection = 4;  // camera, phone, a laptop for debugging
    wc.ap.authmode = WIFI_AUTH_WPA2_PSK;  // plain WPA2, no PMF: older cameras may not do WPA3/PMF
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());
    printf("Wi-Fi AP \"%s\" / \"%s\", page at http://192.168.4.1\n", AP_SSID, AP_PASS);
}

// ---- captive DNS: answers every A query with the box's address (the DHCP server hands out the box as DNS) ----
static void dns_task(void*) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(53);
    if (fd < 0 || bind(fd, (sockaddr*)&a, sizeof a) != 0) {
        printf("dns: no socket\n");
        vTaskDelete(nullptr);
    }
    uint8_t q[512];
    for (;;) {
        sockaddr_in from{};
        socklen_t fl = sizeof from;
        int n = recvfrom(fd, q, sizeof q - 16, 0, (sockaddr*)&from, &fl);
        if (n < 12 || (q[2] & 0x80) || q[4] != 0 || q[5] != 1) continue;  // queries with one question only
        int i = 12;
        while (i < n && q[i]) i += q[i] + 1;  // QNAME labels
        if (i + 5 > n) continue;
        bool type_a = q[i + 1] == 0 && q[i + 2] == 1;
        int end = i + 5;  // after QTYPE, QCLASS
        q[2] = 0x84 | (q[2] & 1);  // response, authoritative, keep RD
        q[3] = 0;
        q[6] = 0, q[7] = type_a;  // one answer for A, none for AAAA and the rest
        memset(q + 8, 0, 4);       // no authority / additional records
        if (type_a) {
            const uint8_t ans[] = {0xC0, 12, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 192, 168, 4, 1};  // name ptr, A, IN, TTL 60
            memcpy(q + end, ans, sizeof ans);
            end += sizeof ans;
        }
        sendto(fd, q, end, 0, (sockaddr*)&from, fl);
    }
}

// ---- the camera: one session shared by console and web, one user at a time ----
static std::mutex g_cam_mx;
static std::unique_ptr<SonyCamera> g_cam;
static uint32_t g_cam_at = 0;          // IP of the open session
static int64_t g_cam_used = 0;         // esp_timer time the open session was last handed out, us
// What the page reads while the camera is busy with a shot (a Bulb exposure can take minutes).
static std::mutex g_state_mx;          // guards the two below; never held while talking to the camera
static std::vector<uint8_t> g_frame;   // last shot, reduced JPEG (lands in PSRAM)
static std::string g_last_state;       // last good camera state JSON
static double g_busy = -1;             // last shot: shutter press to image ready, s (long exposure NR check)
static CameraState g_cs;               // last good camera state (auto exposure: current settings, ISO list)
static float g_med_all = -1, g_med_top = -1;  // last shot: median brightness (sRGB 0..1) of all / the upper half

// ---- frame brightness: the ROM JPEG decoder at 1/8 scale, one luma histogram for all, one for the upper half ----
struct Jsrc { const std::vector<uint8_t>* j; size_t at; uint32_t all[256], top[256]; };
static UINT jpeg_in(JDEC* d, BYTE* buf, UINT n) {
    auto* s = (Jsrc*)d->device;
    n = std::min<size_t>(n, s->j->size() - s->at);
    if (buf) memcpy(buf, s->j->data() + s->at, n);
    s->at += n;
    return n;
}
static UINT jpeg_out(JDEC* d, void* bmp, JRECT* r) {
    auto* s = (Jsrc*)d->device;
    auto* p = (const uint8_t*)bmp;
    unsigned half = (d->height >> 3) / 2;  // output rows are 1/8 of the image
    for (unsigned y = r->top; y <= r->bottom; y++)
        for (unsigned x = r->left; x <= r->right; x++, p += 3) {
            uint8_t v = (54 * p[0] + 183 * p[1] + 19 * p[2]) >> 8;  // Rec.709 luma, as the page measures
            s->all[v]++;
            if (y < half) s->top[v]++;
        }
    return 1;
}
static float hist_median(const uint32_t* h) {
    uint32_t n = 0, c = 0;
    for (int v = 0; v < 256; v++) n += h[v];
    for (int v = 0; v < 256; v++)
        if ((c += h[v]) * 2 >= n) return v / 255.f;
    return 1;
}
static bool jpeg_medians(const std::vector<uint8_t>& j, float* all, float* top) {
    std::unique_ptr<Jsrc> s(new Jsrc{&j, 0, {}, {}});
    std::unique_ptr<uint8_t[]> work(new uint8_t[4096]);
    JDEC d;
    if (jd_prepare(&d, jpeg_in, work.get(), 4096, s.get()) != JDR_OK || jd_decomp(&d, jpeg_out, 3) != JDR_OK)
        return false;
    *all = hist_median(s->all);
    *top = hist_median(s->top);
    return true;
}

static std::array<uint8_t, 16> pairing_guid() {
    std::array<uint8_t, 16> g{};
    for (int i = 0; i < 16; i++) {
        char b[3] = {LAPSE_GUID[2 * i], LAPSE_GUID[2 * i + 1], 0};
        g[i] = uint8_t(strtoul(b, nullptr, 16));
    }
    return g;
}

static std::string json_str(const std::string& s) {
    std::string o = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') o += '\\';
        if ((unsigned char)c >= 0x20) o += c;
    }
    return o + "\"";
}

static std::string json_error(const std::string& e) { return "{\"ok\":false,\"error\":" + json_str(e) + "}"; }

static size_t frame_size() {
    std::lock_guard<std::mutex> l(g_state_mx);
    return g_frame.size();
}

static std::string state_json(const CameraState& s, uint32_t ip) {
    char b[320];
    snprintf(b, sizeof b,
             "{\"ok\":true,\"camera\":\"" IPSTR "\",\"manual\":%d,\"shutter\":%g,\"iso\":%d,\"aperture\":%.1f,"
             "\"mf\":%d,\"raw\":%d,\"battery\":%d,\"shots\":%ld,\"overheat\":%d,\"frame\":%u,\"busy\":%.1f,\"isos\":[",
             IP2STR((esp_ip4_addr_t*)&ip), s.manual_mode, s.shutter_s, s.iso, s.aperture, s.manual_focus, s.raw,
             s.battery_pct, s.shots_left, s.overheating, (unsigned)frame_size(), g_busy);
    std::string j = b;
    for (size_t i = 0; i < s.iso_values.size(); i++) j += (i ? "," : "") + std::to_string(s.iso_values[i]);
    j += "],\"apertures\":[";
    for (size_t i = 0; i < s.apertures.size(); i++) {
        char f[24];
        snprintf(f, sizeof f, "%s%g", i ? "," : "", s.apertures[i]);
        j += f;
    }
    return j + "]}";
}

// cmd: info | iso | shutter | aperture | capture. Opens the session if needed, drops it on any failure
// (the next call reconnects). Returns the camera state as JSON, or {"ok":false,"error":...}.
static std::atomic<bool> g_lapse_on{false};
static std::atomic<int> g_lapse_gen{0};  // bumped by every start/stop: a shot of an older run is not counted

// The camera session, opened if needed. Call with g_cam_mx held; null + error when the camera can't be reached.
static SonyCamera* cam_open(std::string& err) {
    uint32_t ip = camera_ip();
    if (!ip) {
        std::lock_guard<std::mutex> lc(g_clients_mx);
        err = g_cam_mac_set ? "camera " + mac_str(g_cam_mac) + " is not on the network" : "no camera on the network";
        return nullptr;
    }
    if (g_cam && g_cam_at != ip) g_cam.reset();
    // The ZV-E10 drops a session left idle for about a minute without a word, and the next command fails:
    // check an idle one first. A failed check costs nothing; a retry after a failed shot could shoot twice.
    CameraState alive;
    if (g_cam && esp_timer_get_time() - g_cam_used > 20000000 && !g_cam->read(alive)) {
        printf("camera session went stale (%s), reconnecting\n", g_cam->error().c_str());
        g_cam.reset();
    }
    char ips[16];
    snprintf(ips, sizeof ips, IPSTR, IP2STR((esp_ip4_addr_t*)&ip));
    if (!g_cam) {
        g_cam.reset(new SonyCamera(ips, pairing_guid(), "astrohelper"));
        g_cam_at = ip;
        if (!g_cam->connect()) {
            err = std::string("connect ") + ips + ": " + g_cam->error();
            g_cam.reset();
            return nullptr;
        }
    }
    g_cam_used = esp_timer_get_time();
    return g_cam.get();
}

// Live view for framing and focus: zoom 0 = whole frame, else the camera's focus magnifier around (x, y).
static std::string live_frame(std::vector<uint8_t>& j, double zoom, double x, double y) {
    if (g_lapse_on) return "a timelapse is running";
    std::lock_guard<std::mutex> l(g_cam_mx);
    std::string e;
    SonyCamera* c = cam_open(e);
    if (!c) return e;
    if (c->live_view(j, zoom, x, y)) return "";
    e = c->error();
    g_cam.reset();  // reconnect next time, as camera_cmd does on any failure
    return e;
}

static std::string camera_cmd(const char* cmd, const char* arg) {
    std::unique_lock<std::mutex> l(g_cam_mx, std::defer_lock);
    if (!strcmp(cmd, "info") && !l.try_lock()) {  // a shot in progress: answer from the last state, don't wait
        std::lock_guard<std::mutex> ls(g_state_mx);
        return g_last_state.empty() ? json_error("camera is busy with a shot") : g_last_state;
    }
    if (!l.owns_lock()) l.lock();
    std::string err;
    if (!cam_open(err)) return json_error(err);
    uint32_t ip = g_cam_at;
    SonyCamera& c = *g_cam;
    if (!strcmp(cmd, "op") && arg) {  // "op 9202,12c,1": raw PTP operation, reply data as hex
        std::vector<uint32_t> ps;
        for (const char* a = strchr(arg, ','); a; a = strchr(a + 1, ',')) ps.push_back(strtoul(a + 1, nullptr, 16));
        std::vector<uint8_t> in;
        uint16_t rc = c.raw_op(strtoul(arg, nullptr, 16), ps, in);
        if (rc != 0x2001) g_cam.reset();
        char h[48];
        snprintf(h, sizeof h, "rc %04x, %u bytes:", rc, (unsigned)in.size());
        std::string o = h;
        for (size_t i = 0; i < in.size() && i < 4096; i++) snprintf(h, 4, "%02x", in[i]), o += (i % 32 ? "" : "\n") + std::string(h);
        return o;
    }
    if (!strcmp(cmd, "prop") || !strcmp(cmd, "set") || !strcmp(cmd, "press") || !strcmp(cmd, "lv")) {
        // probing from the USB console: "prop d254", "set d254,0x3bffffffff,8", "lv" -> frame / /frame.jpg
        unsigned code = 0, size = 0;
        unsigned long long v = 0;
        char out[512];
        if (!strcmp(cmd, "lv")) {  // lv [zoom,x,y]
            std::vector<uint8_t> j;
            double z = 0, x = .5, y = .5;
            if (arg) sscanf(arg, "%lf,%lf,%lf", &z, &x, &y);
            int64_t t0 = esp_timer_get_time();
            if (!c.live_view(j, z, x, y)) {
                std::string e = c.error();
                g_cam.reset();  // reconnect next time, as camera_cmd does on any failure
                return json_error(e);
            }
            float ma = -1, mt = -1;
            jpeg_medians(j, &ma, &mt);
            snprintf(out, sizeof out, "live view %u bytes in %d ms, median %.3f", (unsigned)j.size(),
                     int((esp_timer_get_time() - t0) / 1000), ma);
            std::lock_guard<std::mutex> ls(g_state_mx);
            g_frame.swap(j);
            return out;
        }
        if (!arg || sscanf(arg, "%x,%lli,%u", &code, (long long*)&v, &size) < (strcmp(cmd, "prop") ? 3 : 1))
            return json_error("prop <hex> | set|press <hex>,<value>,<bytes>");
        if (strcmp(cmd, "prop")) {
            if (!c.raw_set(code, (long long)v, size, !strcmp(cmd, "press"))) {
                g_cam.reset();  // the ZV-E10 may drop the session after a refusal
                return json_error("camera refused");
            }
            vTaskDelay(pdMS_TO_TICKS(500));  // let the camera apply it before reading back
        }
        const SonyProp* p = c.raw_prop(code);
        if (!p) return json_error("no such property");
        int n = snprintf(out, sizeof out, "%04x type %x %s value 0x%llx (%lld) values", code, p->type,
                         p->writable ? "rw" : "ro", (unsigned long long)p->value, (long long)p->value);
        for (int64_t x : p->values)
            if (n < (int)sizeof out - 24) n += snprintf(out + n, sizeof out - n, " 0x%llx", (unsigned long long)x);
        return out;
    }
    bool ok = true;
    if (!strcmp(cmd, "iso")) {
        ok = arg && c.set_iso(strcmp(arg, "auto") ? atoi(arg) : 0);
    } else if (!strcmp(cmd, "shutter")) {
        const char* slash = arg ? strchr(arg, '/') : nullptr;
        ok = arg && c.set_shutter(!strcmp(arg, "bulb") ? 0 : slash ? atof(arg) / atof(slash + 1) : atof(arg));
    } else if (!strcmp(cmd, "aperture")) {
        ok = arg && c.set_aperture(atof(arg));
    } else if (!strcmp(cmd, "capture")) {
        Frame fr;
        ok = c.capture(arg ? atof(arg) : 0, &fr);
        if (ok && !fr.jpeg.empty()) {
            float ma = -1, mt = -1;
            jpeg_medians(fr.jpeg, &ma, &mt);
            std::lock_guard<std::mutex> ls(g_state_mx);
            g_frame.swap(fr.jpeg);
            g_med_all = ma, g_med_top = mt;
        }
        if (ok) g_busy = fr.busy_s;
    }
    CameraState s;
    if (ok && c.read(s)) {
        std::string j = state_json(s, ip);
        std::lock_guard<std::mutex> ls(g_state_mx);
        g_cs = s;
        return g_last_state = j;
    }
    std::string e = c.error().empty() ? "bad argument" : c.error();
    g_cam.reset();  // ~SonyCamera closes the session: Sony refuses new ones while a stale one is open
    return json_error(e);
}

// ---- where the box stands (for sunrise times): "lat,lon" in NVS lapse/place, set from the page ----
static std::string place_json() {
    nvs_handle_t h;
    char v[48] = "";
    size_t n = sizeof v;
    if (nvs_open("lapse", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_str(h, "place", v, &n) != ESP_OK) v[0] = 0;
        nvs_close(h);
    }
    float lat, lon;
    if (sscanf(v, "%f,%f", &lat, &lon) != 2) return "{\"ok\":true,\"lat\":null}";
    char b[80];
    snprintf(b, sizeof b, "{\"ok\":true,\"lat\":%.6f,\"lon\":%.6f}", lat, lon);
    return b;
}

// v: "lat,lon" (decimal degrees) or "none"
static std::string place_cmd(const char* v) {
    float lat = 0, lon = 0;
    bool none = !strcmp(v, "none");
    if (!none && (sscanf(v, "%f,%f", &lat, &lon) != 2 || lat < -90 || lat > 90 || lon < -180 || lon > 180))
        return json_error("need latitude,longitude in degrees, e.g. 60.0424,30.4647");
    nvs_handle_t h;
    if (nvs_open("lapse", NVS_READWRITE, &h) != ESP_OK) return json_error("can't save");
    char b[48];
    snprintf(b, sizeof b, "%.6f,%.6f", lat, lon);
    if (none) nvs_erase_key(h, "place");
    else nvs_set_str(h, "place", b);
    nvs_commit(h);
    nvs_close(h);
    return place_json();
}

// ---- timelapse: shoots every <interval> s (start to start) until <frames> good frames; kept in NVS ----
struct LapseErr { char text[64]; int32_t n, first, last; };  // first/last: good frames done by then
struct LapseRun {  // NVS blob "lapse/run"; absent = not running
    float interval, bulb;
    int32_t frames, done;
    int32_t fails, skipped;  // failed slots; slots lost because the shot before ran over
    int32_t ae_on, ae_top;   // auto exposure; measure the upper half (the sky) instead of the whole frame
    Ae ae;
    LapseErr errs[6];        // by kind; when they run out, the last one collects the rest
};
static std::mutex g_lapse_mx;     // guards the three below
static LapseRun g_lapse{};
static int64_t g_lapse_next = 0;  // esp_timer time of the next shot, us
static std::string g_lapse_error;

static void lapse_save() {  // caller holds g_lapse_mx; on = keep the run, off = forget it
    nvs_handle_t h;
    if (nvs_open("lapse", NVS_READWRITE, &h) != ESP_OK) return;
    if (g_lapse_on) nvs_set_blob(h, "run", &g_lapse, sizeof g_lapse);
    else nvs_erase_key(h, "run");
    nvs_commit(h);  // ponytail: ~0.6 KB per frame, ~1.8 MB a night over 24 KB of NVS: ~1000 nights; split if it matters
    nvs_close(h);
}

static void lapse_note(const std::string& e, bool slot) {  // caller holds g_lapse_mx
    if (slot) g_lapse.fails++;
    g_lapse_error = e;
    LapseErr* x = nullptr;
    for (auto& r : g_lapse.errs)
        if (!r.n || !strncmp(r.text, e.c_str(), sizeof r.text - 1)) { x = &r; break; }
    if (!x) {
        x = &g_lapse.errs[5];
        strlcpy(x->text, "other errors", sizeof x->text);
    }
    if (!x->n) strlcpy(x->text, e.c_str(), sizeof x->text), x->first = g_lapse.done;
    x->n++;
    x->last = g_lapse.done;
}

static std::string lapse_json() {
    CameraState cs;
    {
        std::lock_guard<std::mutex> ls(g_state_mx);
        cs = g_cs;
    }
    std::lock_guard<std::mutex> l(g_lapse_mx);
    double next = g_lapse_on ? (g_lapse_next - esp_timer_get_time()) / 1e6 : 0;
    char b[300];
    snprintf(b, sizeof b,
             "{\"ok\":true,\"running\":%d,\"interval\":%g,\"frames\":%ld,\"bulb\":%g,\"done\":%ld,\"fails\":%ld,"
             "\"skipped\":%ld,\"next\":%.1f,\"ae\":%ld,\"t\":%g,\"iso\":%d,\"error\":",
             (int)g_lapse_on, g_lapse.interval, (long)g_lapse.frames, g_lapse.bulb, (long)g_lapse.done,
             (long)g_lapse.fails, (long)g_lapse.skipped, next > 0 ? next : 0, (long)g_lapse.ae_on, cs.shutter_s, cs.iso);
    std::string j = b + json_str(g_lapse_error) + ",\"errors\":[";
    for (auto& r : g_lapse.errs) {
        if (!r.n) break;
        snprintf(b, sizeof b, "%s{\"n\":%ld,\"first\":%ld,\"last\":%ld,\"e\":", j.back() == '[' ? "" : ",",
                 (long)r.n, (long)r.first, (long)r.last);
        j += b + json_str(r.text) + "}";
    }
    return j + "]}";
}

// v: "<interval>,<frames>[,<bulb>[,<top>,<smin>,<smax>,<imin>,<imax>]]" starts (the last five: auto exposure
// limits; top = measure the sky), "stop" stops, empty = status
static std::string lapse_cmd(const char* v) {
    if (v && !strcmp(v, "stop")) {
        std::lock_guard<std::mutex> l(g_lapse_mx);
        g_lapse_on = false;
        g_lapse_gen++;
        lapse_save();
    } else if (v && *v) {
        LapseRun r{};
        int frames = 0, top = 0, imin = 0, imax = 0;
        float smin = 0, smax = 0;
        int n = sscanf(v, "%f,%d,%f,%d,%f,%f,%d,%d", &r.interval, &frames, &r.bulb, &top, &smin, &smax, &imin, &imax);
        r.frames = frames;
        if (n < 2 || r.interval < 1 || r.frames < 1 || r.bulb < 0) return json_error("need interval >= 1 s and frames >= 1");
        if (r.bulb > 0 && r.interval < r.bulb + 3)  // the camera needs ~2-3 s per frame on top of the exposure
            return json_error("interval must be at least the Bulb exposure + 3 s");
        if (n == 8 && r.bulb == 0) {  // ponytail: no auto exposure for Bulb (beyond 30 s); add when night-day needs it
            if (!(smin > 0 && smax >= smin && imin > 0 && imax >= imin)) return json_error("bad auto exposure limits");
            r.ae_on = 1, r.ae_top = top;
            r.ae.smin = smin, r.ae.smax = smax, r.ae.imin = imin, r.ae.imax = imax;
        }
        std::lock_guard<std::mutex> l(g_lapse_mx);
        if (g_lapse_on) return json_error("a timelapse is already running");
        g_lapse = r;
        g_lapse_error.clear();
        g_lapse_on = true;
        g_lapse_gen++;
        lapse_save();
    }
    return lapse_json();
}

static std::string json_error_text(const std::string& j) {  // "error" of a camera_cmd reply
    size_t a = j.find("\"error\":\"");
    if (a == std::string::npos) return "";
    a += 9;
    return j.substr(a, j.find('"', a) - a);
}
static bool json_ok(const std::string& j) { return j.rfind("{\"ok\":true", 0) == 0; }

static void lapse_task(void*) {
    for (;;) {
        while (!g_lapse_on) vTaskDelay(pdMS_TO_TICKS(200));
        int64_t t0 = esp_timer_get_time(), step;
        float bulb;
        int gen;
        {
            std::lock_guard<std::mutex> l(g_lapse_mx);
            gen = g_lapse_gen;
            step = int64_t(g_lapse.interval * 1e6);
            bulb = g_lapse.bulb;
        }
        auto mine = [&] { return g_lapse_on && g_lapse_gen == gen; };
        for (int64_t slot = 0; mine(); slot++) {
            int64_t due = t0 + slot * step;
            if (esp_timer_get_time() > due + step) {  // the last shot overran a whole slot: skip it
                std::lock_guard<std::mutex> l(g_lapse_mx);
                g_lapse.skipped++;
                continue;
            }
            {
                std::lock_guard<std::mutex> l(g_lapse_mx);
                g_lapse_next = due;
            }
            while (mine() && esp_timer_get_time() < due) vTaskDelay(pdMS_TO_TICKS(50));
            if (!mine()) break;
            char arg[16];
            snprintf(arg, sizeof arg, "%g", bulb);
            int64_t shot_at = esp_timer_get_time();
            std::string r = camera_cmd("capture", arg);
            double took = (esp_timer_get_time() - shot_at) / 1e6;
            bool ok = json_ok(r);
            CameraState cs;
            float med = -1;
            if (ok) {
                std::lock_guard<std::mutex> ls(g_state_mx);
                cs = g_cs;
                med = g_lapse.ae_top ? g_med_top : g_med_all;  // ae_top is set once at start: read without the lock
            }
            Exposure cur{cs.shutter_s, cs.iso}, next = cur;
            {
                std::lock_guard<std::mutex> l(g_lapse_mx);
                if (!mine()) break;  // stopped (or restarted) during the shot
                if (ok) {
                    g_lapse.done++;
                    g_lapse_error.clear();
                    if (g_lapse.ae_on && med >= 0 && cur.t > 0 && cur.iso > 0)
                        next = ae::step(g_lapse.ae, med, cur, cs.iso_values);
                } else {
                    lapse_note(json_error_text(r), true);  // failed slot: not counted, the next slot tries again
                }
                if (g_lapse.done >= g_lapse.frames) g_lapse_on = false;
                lapse_save();
                printf("\nlapse %ld/%ld %.1fs %gs ISO %d median %.2f ae %+.2f EV %s\n", (long)g_lapse.done,
                       (long)g_lapse.frames, took, cur.t, cur.iso, med, g_lapse.ae.err, g_lapse_error.c_str());
            }
            // apply the next exposure between shots, without holding the run (the page keeps polling)
            std::string e;
            if (mine() && next.t != cur.t) {
                snprintf(arg, sizeof arg, "%.6g", next.t);
                if (!json_ok(r = camera_cmd("shutter", arg))) e = "auto exposure: " + json_error_text(r);
            }
            if (mine() && e.empty() && next.iso != cur.iso) {
                snprintf(arg, sizeof arg, "%d", next.iso);
                if (!json_ok(r = camera_cmd("iso", arg))) e = "auto exposure: " + json_error_text(r);
            }
            if (!e.empty()) {
                std::lock_guard<std::mutex> l(g_lapse_mx);
                lapse_note(e, false);
            }
        }
    }
}

static void lapse_resume() {  // a run that was going when the box lost power goes on
    nvs_handle_t h;
    if (nvs_open("lapse", NVS_READONLY, &h) != ESP_OK) return;
    size_t n = sizeof g_lapse;
    if (nvs_get_blob(h, "run", &g_lapse, &n) == ESP_OK && n == sizeof g_lapse && g_lapse.done < g_lapse.frames) {
        g_lapse_on = true;
        printf("resuming timelapse: %ld/%ld frames, every %g s\n", (long)g_lapse.done, (long)g_lapse.frames,
               g_lapse.interval);
    }
    nvs_close(h);
}

// ---- web page ----
extern const char index_html[] asm("_binary_index_html_start");
extern const char profiles_json[] asm("_binary_timelapse_json_start");  // profiles/timelapse.json: scenes, lenses, cameras
extern const char tz_json[] asm("_binary_tz_json_start");               // profiles/tz.json: time zone -> main city

static uint32_t note_peer(httpd_req_t* req) {  // marks the asker as a browser, returns its IP (0 = unknown)
    sockaddr_storage a{};
    socklen_t n = sizeof a;
    uint32_t ip = 0;
    if (getpeername(httpd_req_to_sockfd(req), (sockaddr*)&a, &n) != 0) return 0;
    if (a.ss_family == AF_INET) ip = ((sockaddr_in*)&a)->sin_addr.s_addr;
#if CONFIG_LWIP_IPV6
    else if (a.ss_family == AF_INET6) ip = ((sockaddr_in6*)&a)->sin6_addr.un.u32_addr[3];  // v4-mapped
#endif
    if (ip) mark_browser(ip);
    return ip;
}

static esp_err_t page(httpd_req_t* req) {
    note_peer(req);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, index_html, HTTPD_RESP_USE_STRLEN);
}

// Any unknown URL (captive.apple.com/hotspot-detect.html, /generate_204, ...) goes to the page.
static esp_err_t to_page(httpd_req_t* req, httpd_err_code_t) {
    note_peer(req);  // a phone probing the network is not the camera
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    return httpd_resp_send(req, "OpenTimelapse", HTTPD_RESP_USE_STRLEN);  // iOS wants a body to show the portal
}

static esp_err_t profiles(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, req->uri[1] == 't' ? tz_json : profiles_json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t frame(httpd_req_t* req) {
    std::lock_guard<std::mutex> l(g_state_mx);
    if (g_frame.empty()) return httpd_resp_send_404(req);
    httpd_resp_set_type(req, "image/jpeg");
    return httpd_resp_send(req, (const char*)g_frame.data(), g_frame.size());
}

// /live.jpg?z=<zoom>&x=<0..1>&y=<0..1>: a live view frame, magnified when z > 1
static esp_err_t live(httpd_req_t* req) {
    char q[64] = {}, v[16];
    double z = 0, x = .5, y = .5;
    if (httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK) {
        if (httpd_query_key_value(q, "z", v, sizeof v) == ESP_OK) z = atof(v);
        if (httpd_query_key_value(q, "x", v, sizeof v) == ESP_OK) x = atof(v);
        if (httpd_query_key_value(q, "y", v, sizeof v) == ESP_OK) y = atof(v);
    }
    std::vector<uint8_t> j;
    std::string e = live_frame(j, z, x, y);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (!e.empty()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, json_error(e).c_str());
    }
    httpd_resp_set_type(req, "image/jpeg");
    return httpd_resp_send(req, (const char*)j.data(), j.size());
}

// /api/<cmd>?v=<arg>; /api/time?v=<epoch ms> from the phone.
static esp_err_t api(httpd_req_t* req) {
    uint32_t me = note_peer(req);
    char cmd[16] = {}, q[80] = {}, v[48] = {};
    sscanf(req->uri, "/api/%15[a-z]", cmd);
    bool has_v = httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK &&
                 httpd_query_key_value(q, "v", v, sizeof v) == ESP_OK;
    std::string out;
    if (!strcmp(cmd, "time") && has_v) {
        long long ms = atoll(v);
        timeval tv{time_t(ms / 1000), suseconds_t(ms % 1000 * 1000)};
        settimeofday(&tv, nullptr);
        out = "{\"ok\":true}";
    } else if (!strcmp(cmd, "clients")) {
        out = clients_json(me);
    } else if (!strcmp(cmd, "camera") && has_v) {
        out = save_camera_mac(v) ? clients_json(me) : json_error("bad MAC address");
    } else if (!strcmp(cmd, "lapse")) {
        out = lapse_cmd(has_v ? v : nullptr);
    } else if (!strcmp(cmd, "place")) {
        out = has_v ? place_cmd(v) : place_json();
    } else if (!strcmp(cmd, "state")) {
        out = camera_cmd("info", nullptr);
    } else if (!strcmp(cmd, "capture") && g_lapse_on) {
        out = json_error("a timelapse is running");
    } else if (!strcmp(cmd, "iso") || !strcmp(cmd, "shutter") || !strcmp(cmd, "aperture") || !strcmp(cmd, "capture")) {
        // ponytail: during a timelapse this waits for the current shot (httpd is single-threaded)
        out = camera_cmd(cmd, has_v ? v : nullptr);
    } else {
        out = json_error("unknown command");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, out.data(), out.size());
}

static void start_web() {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 12288;  // the camera driver runs on this task
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    cfg.lru_purge_enable = true;  // phones open many probe connections; drop the oldest instead of refusing
    httpd_handle_t h;
    ESP_ERROR_CHECK(httpd_start(&h, &cfg));
    httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = page, .user_ctx = nullptr},
        {.uri = "/frame.jpg", .method = HTTP_GET, .handler = frame, .user_ctx = nullptr},
        {.uri = "/live.jpg", .method = HTTP_GET, .handler = live, .user_ctx = nullptr},
        {.uri = "/profiles.json", .method = HTTP_GET, .handler = profiles, .user_ctx = nullptr},
        {.uri = "/tz.json", .method = HTTP_GET, .handler = profiles, .user_ctx = nullptr},
        {.uri = "/api/*", .method = HTTP_GET, .handler = api, .user_ctx = nullptr},
        {.uri = "/api/*", .method = HTTP_POST, .handler = api, .user_ctx = nullptr},
    };
    for (auto& u : uris) httpd_register_uri_handler(h, &u);
    httpd_register_err_handler(h, HTTPD_404_NOT_FOUND, to_page);
}

// ---- USB console ----
static void print_mem() {
    printf("heap: internal %u free, PSRAM %u free of %u\n", heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           heap_caps_get_free_size(MALLOC_CAP_SPIRAM), heap_caps_get_total_size(MALLOC_CAP_SPIRAM));
}

static void run(char* line) {
    char* cmd = strtok(line, " ");
    char* arg = strtok(nullptr, " ");
    if (!cmd) return;
    if (!strcmp(cmd, "mem")) return print_mem();
    if (!strcmp(cmd, "wifi")) {  // radio link of each client: is a slow download the camera or the air?
        wifi_sta_list_t l{};
        wifi_bandwidth_t bw;
        uint8_t prim; wifi_second_chan_t sec;
        esp_wifi_get_bandwidth(WIFI_IF_AP, &bw);
        esp_wifi_get_channel(&prim, &sec);
        printf("AP channel %u, %s\n", prim, bw == WIFI_BW40 ? "HT40" : "HT20");
        esp_wifi_ap_get_sta_list(&l);
        for (int i = 0; i < l.num; i++)
            printf("%s rssi %d dBm, 11b%d g%d n%d\n", mac_str(l.sta[i].mac).c_str(), l.sta[i].rssi,
                   l.sta[i].phy_11b, l.sta[i].phy_11g, l.sta[i].phy_11n);
        return;
    }
    if (!strcmp(cmd, "place")) return (void)printf("%s\n", (arg ? place_cmd(arg) : place_json()).c_str());
    if (!strcmp(cmd, "lapse")) {  // lapse 10 360 [bulb] -> "10,360,bulb"
        std::string v = arg ? arg : "";
        for (char* a; (a = strtok(nullptr, " "));) v += std::string(",") + a;
        return (void)printf("%s\n", lapse_cmd(v.c_str()).c_str());
    }
    if (!strcmp(cmd, "clients")) return (void)printf("%s\n", clients_json(0).c_str());
    if (!strcmp(cmd, "frame")) {  // last shot as hex, to check the measurement on a computer
        std::lock_guard<std::mutex> ls(g_state_mx);
        printf("frame %u median %.3f top %.3f\n", (unsigned)g_frame.size(), g_med_all, g_med_top);
        for (size_t i = 0; i < g_frame.size(); i++) {
            printf(i % 64 == 63 ? "%02x\n" : "%02x", g_frame[i]);
            if (i % 1024 == 1023) fflush(stdout), vTaskDelay(pdMS_TO_TICKS(10));  // USB console drops what it can't send
        }
        return (void)printf("\nend\n");
    }
    if (!strcmp(cmd, "camera") && arg) {
        printf("%s\n", save_camera_mac(arg) ? clients_json(0).c_str() : "bad MAC address");
        return;
    }
    if (!strcmp(cmd, "set") || !strcmp(cmd, "press") || !strcmp(cmd, "op") || !strcmp(cmd, "lv")) {  // set d254 0x3bffffffff 8 -> "d254,0x3bffffffff,8"
        std::string v = arg ? arg : "";
        for (char* a; (a = strtok(nullptr, " "));) v += std::string(",") + a;
        return (void)printf("%s\n", camera_cmd(cmd, v.c_str()).c_str());
    }
    if (!strstr(" info iso shutter aperture capture prop lv ", (std::string(" ") + cmd + " ").c_str())) {
        printf("commands: info | iso <N|auto> | shutter <1/250|10|bulb> | aperture <f> | capture [bulb_s] | clients |"
               " camera <mac|none> | lapse [<interval_s> <frames> [bulb_s] | stop] | place [lat,lon|none] | frame | mem\n"
               "probe: prop <hex> | set|press <hex> <value> <bytes> | lv [zoom x y] (live view -> frame) | op <hex> [params]\n");
        return;
    }
    printf("%s\n", camera_cmd(cmd, arg).c_str());
}

extern "C" void app_main() {
    esp_err_t r = nvs_flash_init();  // Wi-Fi keeps calibration data in NVS
    if (r == ESP_ERR_NVS_NO_FREE_PAGES || r == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        r = nvs_flash_init();
    }
    ESP_ERROR_CHECK(r);
    load_camera_mac();
    lapse_resume();

    // Blocking stdin over the native USB port
    usb_serial_jtag_driver_config_t uc = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&uc));
    usb_serial_jtag_vfs_use_driver();
    setvbuf(stdin, nullptr, _IONBF, 0);

    printf("\nOpenTimelapse ESP32 step 2\n");
    print_mem();
    start_ap();
    for (const char* t : {"httpd_uri", "httpd_txrx", "httpd_parse"}) esp_log_level_set(t, ESP_LOG_ERROR);  // probe noise
    start_web();
    xTaskCreate(dns_task, "dns", 4096, nullptr, 5, nullptr);
    xTaskCreate(lapse_task, "lapse", 12288, nullptr, 5, nullptr);  // the camera driver runs on it too
    char line[128];
    printf("> ");
    for (;;) {
        fflush(stdout);
        if (!fgets(line, sizeof line, stdin)) continue;
        line[strcspn(line, "\r\n")] = 0;
        if (!*line) continue;  // CR+LF from the terminal gives an empty line
        run(line);
        printf("> ");
    }
}
