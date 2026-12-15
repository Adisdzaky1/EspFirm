/*
  ESP32 WiFi Repeater (STA + AP + NAT) + Halaman Pengaturan Web
  Board  : ESP32 DevKit V1 (WROOM-32)
  Core   : arduino-esp32 versi 3.x (NAPT sudah aktif di build core ini)

  Cara pakai:
    1. Sambung HP/laptop ke hotspot repeater
    2. Buka alamat yang tertera di Serial Monitor (biasanya http://192.168.50.1)
    3. Login: user "admin", password awal "admin"
    4. Ubah SSID/password WiFi sumber & hotspot, lalu "Simpan & Restart"

  Reset ke pengaturan awal: tahan tombol BOOT (GPIO0) selama 5 detik.
*/

#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include "esp_wifi.h"
#include "esp_netif.h"
#include "lwip/lwip_napt.h"
#include "lwip/tcpip.h"
#include "dhcpserver/dhcpserver.h"

// ====== PENGATURAN AWAL (dipakai saat pertama kali / setelah reset) ======
#define DEF_STA_SSID   ""               // kosong = belum diatur, atur lewat web
#define DEF_STA_PASS   ""
#define DEF_AP_SSID    "WiFi-Repeater"
#define DEF_AP_PASS    "12345678"       // minimal 8 karakter
#define DEF_ADMIN_PASS "admin"

const int AP_MAX_CLIENT = 6;
const int PIN_RESET     = 0;            // tombol BOOT

// Subnet hotspot harus BEDA dari subnet router (misal router 192.168.1.x)
IPAddress AP_IP(192, 168, 50, 21);
IPAddress AP_GW(192, 168, 50, 21);
IPAddress AP_MASK(255, 255, 255, 0);
// =========================================================================

struct Config {
  String staSsid, staPass;
  String apSsid, apPass;
  String adminPass;
} cfg;

Preferences prefs;
WebServer server(80);

bool natAktif = false;
bool pernahTerhubung = false;  // sudah pernah tersambung ke router sejak boot
unsigned long restartAt = 0;   // 0 = tidak ada jadwal restart

// ---------- Penyimpanan ----------
void loadConfig() {
  prefs.begin("cfg", false);
  cfg.staSsid   = prefs.getString("staSsid", DEF_STA_SSID);
  cfg.staPass   = prefs.getString("staPass", DEF_STA_PASS);
  cfg.apSsid    = prefs.getString("apSsid", DEF_AP_SSID);
  cfg.apPass    = prefs.getString("apPass", DEF_AP_PASS);
  cfg.adminPass = prefs.getString("admPass", DEF_ADMIN_PASS);
  prefs.end();
}

void saveConfig() {
  prefs.begin("cfg", false);
  prefs.putString("staSsid", cfg.staSsid);
  prefs.putString("staPass", cfg.staPass);
  prefs.putString("apSsid", cfg.apSsid);
  prefs.putString("apPass", cfg.apPass);
  prefs.putString("admPass", cfg.adminPass);
  prefs.end();
}

void resetConfig() {
  prefs.begin("cfg", false);
  prefs.clear();
  prefs.end();
}

// ---------- Util ----------
String htmlEsc(const String& s) {
  String o;
  o.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    switch (c) {
      case '&':  o += "&amp;";  break;
      case '<':  o += "&lt;";   break;
      case '>':  o += "&gt;";   break;
      case '"':  o += "&quot;"; break;
      case '\'': o += "&#39;";  break;
      default:   o += c;
    }
  }
  return o;
}

String jsonEsc(const String& s) {
  String o;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') { o += '\\'; o += c; }
    else if ((uint8_t)c < 0x20) { /* buang karakter kontrol */ }
    else o += c;
  }
  return o;
}

// ---------- NAT ----------
void aktifkanNAT() {
  esp_netif_t* apNetif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
  if (!apNetif) {
    Serial.println("Gagal ambil netif AP");
    return;
  }

  // Client hotspot memakai DNS dari router
  esp_netif_dns_info_t dns;
  dns.ip.type = ESP_IPADDR_TYPE_V4;
  dns.ip.u_addr.ip4.addr = (uint32_t)WiFi.dnsIP(0);
  if (dns.ip.u_addr.ip4.addr == 0) {
    dns.ip.u_addr.ip4.addr = (uint32_t)IPAddress(8, 8, 8, 8);
  }

  esp_netif_dhcps_stop(apNetif);
  esp_netif_set_dns_info(apNetif, ESP_NETIF_DNS_MAIN, &dns);
  uint8_t offerDns = OFFER_DNS;
  esp_netif_dhcps_option(apNetif, ESP_NETIF_OP_SET,
                         ESP_NETIF_DOMAIN_NAME_SERVER, &offerDns, sizeof(offerDns));
  esp_netif_dhcps_start(apNetif);

  // ip_napt_enable() mengatur timer lwIP, jadi WAJIB dipanggil dengan kunci TCPIP core.
  // Tanpa ini ESP32 crash: "Required to lock TCPIP core functionality!"
  LOCK_TCPIP_CORE();
  ip_napt_enable((uint32_t)AP_IP, 1);
  UNLOCK_TCPIP_CORE();
  natAktif = true;
  Serial.println("NAT aktif. Repeater siap.");
}

// Alasan putus STA (untuk diagnosis di Serial Monitor)
const char* alasanTeks(int r) {
  switch (r) {
    case 2:   return "AUTH_EXPIRE";
    case 15:  return "4WAY_HANDSHAKE_TIMEOUT (password salah?)";
    case 200: return "BEACON_TIMEOUT (sinyal lemah)";
    case 201: return "NO_AP_FOUND (SSID tidak terlihat / bukan 2.4GHz / terlalu jauh)";
    case 202: return "AUTH_FAIL (password salah / keamanan tidak cocok)";
    case 203: return "ASSOC_FAIL";
    case 204: return "HANDSHAKE_TIMEOUT (password salah?)";
    case 205: return "CONNECTION_FAIL";
    default:  return "";
  }
}

void onStaPutus(WiFiEvent_t event, WiFiEventInfo_t info) {
  int r = info.wifi_sta_disconnected.reason;
  Serial.printf("STA putus, alasan: %d %s\n", r, alasanTeks(r));
}

// Subnet hotspot TIDAK BOLEH sama dengan subnet router. Kalau bentrok,
// pindahkan hotspot ke subnet lain secara otomatis.
void pastikanSubnetBeda() {
  uint32_t sta     = (uint32_t)WiFi.localIP();
  uint32_t staMask = (uint32_t)WiFi.subnetMask();
  uint32_t apMask  = (uint32_t)AP_MASK;
  IPAddress kandidat[] = { AP_IP, IPAddress(192, 168, 50, 1), IPAddress(10, 50, 50, 1),
                           IPAddress(172, 16, 50, 1), IPAddress(192, 168, 77, 1) };
  for (size_t i = 0; i < sizeof(kandidat) / sizeof(kandidat[0]); i++) {
    uint32_t a = (uint32_t)kandidat[i];
    bool bentrok = ((sta & apMask) == (a & apMask)) || ((sta & staMask) == (a & staMask));
    if (bentrok) continue;
    if (a != (uint32_t)AP_IP) {
      Serial.printf("Subnet bentrok dengan router! Hotspot dipindah ke %s\n",
                    kandidat[i].toString().c_str());
      AP_IP = kandidat[i];
      AP_GW = kandidat[i];
      WiFi.softAPConfig(AP_IP, AP_GW, AP_MASK);
    }
    return;
  }
  Serial.println("Peringatan: semua subnet kandidat bentrok dengan router.");
}

// ---------- Halaman web ----------
const char PAGE_HEAD[] PROGMEM = R"rawliteral(<!DOCTYPE html>
<html lang="id"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>ESP32 Repeater</title>
<style>
body{font-family:system-ui,sans-serif;background:#f3f4f6;margin:0;padding:16px;color:#111}
.card{max-width:440px;margin:0 auto;background:#fff;border-radius:12px;padding:18px;box-shadow:0 1px 4px #0002}
h1{font-size:20px;margin:0 0 12px}h2{font-size:15px;margin:20px 0 6px;border-top:1px solid #e5e7eb;padding-top:14px}
label{display:block;font-size:13px;margin:10px 0 4px;color:#374151}
input[type=text],input[type=password]{width:100%;box-sizing:border-box;padding:10px;border:1px solid #d1d5db;border-radius:8px;font-size:15px}
.chk{display:flex;gap:8px;align-items:center}
button{margin-top:14px;padding:10px 14px;border:0;border-radius:8px;background:#2563eb;color:#fff;font-size:15px;width:100%}
button.sec{background:#e5e7eb;color:#111;width:auto;font-size:13px;margin-top:8px}
.st{font-size:13px;line-height:1.6;background:#f9fafb;border-radius:8px;padding:10px}
.ok{color:#15803d}.bad{color:#b91c1c}
.net{display:flex;justify-content:space-between;padding:8px;border-bottom:1px solid #eee;font-size:14px;cursor:pointer}
.err{background:#fee2e2;color:#991b1b;padding:10px;border-radius:8px;margin-bottom:10px}
</style></head><body><div class="card">
)rawliteral";

const char PAGE_SCRIPT[] PROGMEM = R"rawliteral(
<script>
function scan(){
  var l=document.getElementById('list');l.innerHTML='Memindai... (hotspot bisa putus sesaat)';
  fetch('/scan').then(r=>r.json()).then(a=>{
    if(!a.length){l.innerHTML='Tidak ada jaringan ditemukan.';return;}
    l.innerHTML='';
    a.forEach(n=>{var d=document.createElement('div');d.className='net';
      d.textContent=n.s;var r=document.createElement('span');r.textContent=n.r+' dBm';d.appendChild(r);
      d.onclick=function(){document.getElementById('ssid').value=n.s;l.innerHTML='';};
      l.appendChild(d);});
  }).catch(e=>{l.innerHTML='Gagal memindai, coba lagi.';});
}
</script></div></body></html>
)rawliteral";

bool cekLogin() {
  if (!server.authenticate("admin", cfg.adminPass.c_str())) {
    server.requestAuthentication();
    return false;
  }
  return true;
}

void kirimHalaman(const String& body) {
  String html = FPSTR(PAGE_HEAD);
  html += body;
  html += FPSTR(PAGE_SCRIPT);
  server.send(200, "text/html; charset=utf-8", html);
}

void handleRoot() {
  if (!cekLogin()) return;
  String b;
  b.reserve(2500);
  b += "<h1>ESP32 WiFi Repeater</h1>";

  // Status
  b += "<div class='st'>";
  if (WiFi.status() == WL_CONNECTED) {
    b += "WiFi sumber: <b class='ok'>Terhubung</b> (" + htmlEsc(WiFi.SSID()) + ")<br>";
    b += "IP: " + WiFi.localIP().toString() + " | Kanal: " + String(WiFi.channel()) +
         " | RSSI: " + String(WiFi.RSSI()) + " dBm<br>";
  } else {
    b += "WiFi sumber: <b class='bad'>Tidak terhubung</b><br>";
  }
  b += "Hotspot: " + htmlEsc(cfg.apSsid) + " (" + WiFi.softAPIP().toString() + ") | Client: " +
       String(WiFi.softAPgetStationNum());
  b += "<br>Internet (NAT): ";
  b += natAktif ? "<b class='ok'>Aktif</b>" : "<b class='bad'>Belum aktif</b>";
  b += "</div>";

  // Form
  b += "<form method='POST' action='/save'>";
  b += "<h2>WiFi Sumber (router rumah)</h2>";
  b += "<label>SSID</label><input type='text' id='ssid' name='ssid' maxlength='32' required value='" +
       htmlEsc(cfg.staSsid) + "'>";
  b += "<button type='button' class='sec' onclick='scan()'>Scan WiFi</button><div id='list'></div>";
  b += "<label>Password (kosongkan = tidak diubah)</label>"
       "<input type='password' name='pass' maxlength='63' autocomplete='new-password'>";
  b += "<label class='chk'><input type='checkbox' name='open' value='1'> WiFi terbuka (tanpa password)</label>";

  b += "<h2>Hotspot Repeater</h2>";
  b += "<label>SSID hotspot</label><input type='text' name='apssid' maxlength='32' required value='" +
       htmlEsc(cfg.apSsid) + "'>";
  b += "<label>Password hotspot, min. 8 karakter (kosongkan = tidak diubah)</label>"
       "<input type='password' name='appass' maxlength='63' autocomplete='new-password'>";

  b += "<h2>Halaman Admin</h2>";
  b += "<label>Password admin baru, min. 4 karakter (kosongkan = tidak diubah)</label>"
       "<input type='password' name='admin' maxlength='32' autocomplete='new-password'>";

  b += "<button type='submit'>Simpan &amp; Restart</button></form>";
  kirimHalaman(b);
}

void handleSave() {
  if (!cekLogin()) return;

  String ssid   = server.arg("ssid");
  String pass   = server.arg("pass");
  String apssid = server.arg("apssid");
  String appass = server.arg("appass");
  String adm    = server.arg("admin");
  bool   open   = server.hasArg("open");
  ssid.trim();
  apssid.trim();

  String err;
  if (ssid.length() < 1 || ssid.length() > 32)
    err = "SSID WiFi sumber harus 1-32 karakter.";
  else if (apssid.length() < 1 || apssid.length() > 32)
    err = "SSID hotspot harus 1-32 karakter.";
  else if (apssid == ssid)
    err = "SSID hotspot harus berbeda dari SSID WiFi sumber.";
  else if (!open && pass.length() > 0 && (pass.length() < 8 || pass.length() > 63))
    err = "Password WiFi sumber harus 8-63 karakter.";
  else if (!open && ssid != cfg.staSsid && pass.length() == 0)
    err = "Isi password untuk WiFi sumber yang baru (atau centang WiFi terbuka).";
  else if (appass.length() > 0 && (appass.length() < 8 || appass.length() > 63))
    err = "Password hotspot harus 8-63 karakter.";
  else if (adm.length() > 0 && adm.length() < 4)
    err = "Password admin minimal 4 karakter.";

  if (err.length()) {
    kirimHalaman("<h1>Gagal menyimpan</h1><div class='err'>" + htmlEsc(err) +
                 "</div><button onclick='history.back()'>Kembali</button>");
    return;
  }

  cfg.staSsid = ssid;
  if (open) cfg.staPass = "";
  else if (pass.length()) cfg.staPass = pass;
  cfg.apSsid = apssid;
  if (appass.length()) cfg.apPass = appass;
  if (adm.length()) cfg.adminPass = adm;
  saveConfig();

  kirimHalaman("<h1>Tersimpan</h1><p>ESP32 restart dalam beberapa detik.</p>"
               "<p>Sambungkan kembali HP ke hotspot <b>" + htmlEsc(cfg.apSsid) +
               "</b> lalu buka <b>http://" + WiFi.softAPIP().toString() + "</b>.</p>");
  restartAt = millis() + 2000;
}

void handleScan() {
  if (!cekLogin()) return;
  int n = WiFi.scanNetworks();
  String j = "[";
  bool first = true;
  for (int i = 0; i < n; i++) {
    String s = WiFi.SSID(i);
    if (s.length() == 0) continue;
    if (!first) j += ",";
    first = false;
    j += "{\"s\":\"" + jsonEsc(s) + "\",\"r\":" + String(WiFi.RSSI(i)) + "}";
  }
  j += "]";
  WiFi.scanDelete();
  server.send(200, "application/json", j);
}

void handleNotFound() {
  server.sendHeader("Location", "http://" + WiFi.softAPIP().toString() + "/", true);
  server.send(302, "text/plain", "");
}

// ---------- Setup & loop ----------
void mulaiKonekSTA() {
  if (cfg.staSsid.length() == 0) return;
  WiFi.begin(cfg.staSsid.c_str(), cfg.staPass.c_str());
}

void setup() {
  Serial.begin(115200);
  delay(500);
  pinMode(PIN_RESET, INPUT_PULLUP);

  loadConfig();

  WiFi.mode(WIFI_AP_STA);
  esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
esp_wifi_set_bandwidth(WIFI_IF_AP,  WIFI_BW_HT20);
  WiFi.setSleep(false);
  WiFi.setTxPower(WIFI_POWER_19_5dBm);
  WiFi.setAutoReconnect(true);
  WiFi.onEvent(onStaPutus, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);

  // Hotspot dinyalakan DULU supaya halaman pengaturan selalu bisa dibuka,
  // meski WiFi sumber belum diatur / salah password.
  // Kanal AP otomatis mengikuti kanal router setelah STA tersambung.
  WiFi.softAPConfig(AP_IP, AP_GW, AP_MASK);
  WiFi.softAP(cfg.apSsid.c_str(), cfg.apPass.c_str(), 1, 0, AP_MAX_CLIENT);
  Serial.printf("Hotspot '%s' aktif di %s\n", cfg.apSsid.c_str(),
                WiFi.softAPIP().toString().c_str());

  server.on("/", HTTP_GET, handleRoot);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/scan", HTTP_GET, handleScan);
  server.onNotFound(handleNotFound);
  server.begin();
  Serial.printf("Halaman pengaturan: http://%s\n", WiFi.softAPIP().toString().c_str());

  if (cfg.staSsid.length()) {
    Serial.printf("Menyambung ke %s ...\n", cfg.staSsid.c_str());
    mulaiKonekSTA();
  } else {
    Serial.println("WiFi sumber belum diatur. Buka halaman pengaturan.");
  }
}

void loop() {
  server.handleClient();

  // Jadwal restart setelah simpan
  if (restartAt && millis() > restartAt) {
    ESP.restart();
  }

  // Tahan BOOT 5 detik = reset ke pengaturan awal
  static unsigned long tekanMulai = 0;
  if (digitalRead(PIN_RESET) == LOW) {
    if (!tekanMulai) tekanMulai = millis();
    else if (millis() - tekanMulai > 5000) {
      Serial.println("Reset pengaturan...");
      resetConfig();
      delay(200);
      ESP.restart();
    }
  } else {
    tekanMulai = 0;
  }

  // Aktifkan NAT sekali, begitu STA dapat IP
  if (!natAktif && WiFi.status() == WL_CONNECTED) {
    Serial.printf("Terhubung. IP: %s  Kanal: %d  RSSI: %d dBm\n",
                  WiFi.localIP().toString().c_str(), WiFi.channel(), WiFi.RSSI());
    pernahTerhubung = true;
    Serial.printf("Gateway: %s  Mask: %s  DNS: %s\n",
                  WiFi.gatewayIP().toString().c_str(), WiFi.subnetMask().toString().c_str(),
                  WiFi.dnsIP(0).toString().c_str());
    pastikanSubnetBeda();
    Serial.printf("Hotspot di %s\n", WiFi.softAPIP().toString().c_str());
    aktifkanNAT();
  }

  // Cek koneksi berkala
  static unsigned long cekTerakhir = 0;
  static unsigned long konekTerakhir = 0;
  if (millis() - cekTerakhir > 10000) {
    cekTerakhir = millis();
    if (cfg.staSsid.length() && WiFi.status() != WL_CONNECTED) {
      if (!pernahTerhubung && WiFi.softAPgetStationNum() > 0) {
        // Mode setup: ada perangkat yang sedang membuka hotspot. Hentikan scan/retry
        // ke router supaya radio tidak terganggu dan halaman pengaturan tetap lancar.
        Serial.println("Belum tersambung ke router. Menunggu pengaturan lewat web...");
        WiFi.disconnect();
      } else {
        Serial.printf("Belum tersambung ke '%s' (status %d)\n", cfg.staSsid.c_str(), WiFi.status());
        // Satu percobaan diberi waktu 30 detik; jangan dibatalkan terlalu cepat
        if (millis() - konekTerakhir > 30000) {
          konekTerakhir = millis();
          Serial.println("Mencoba konek ulang...");
          WiFi.disconnect();
          mulaiKonekSTA();
        }
      }
    } else if (WiFi.status() == WL_CONNECTED) {
      Serial.printf("OK | RSSI: %d dBm | Client: %d\n",
                    WiFi.RSSI(), WiFi.softAPgetStationNum());
    }
  }
  delay(2);
}
