#include <winsock2.h>
#include "discord_ipc.h"
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <io.h>
#include <map>
#include <mutex>
#include <regex>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>
#include <winhttp.h>

// --- CONFIGURATION ---
const std::string CLIENT_ID = "896595145959551036";
const std::string IMG_MENU = "sdvx_nabla";
const uintptr_t PLAYER_NAME_OFFSET_HINT = 0x11fe8e1; // legacy fallback offset
const std::string DEFAULT_PLAYER_NAME = "GUEST";

// RyuNET Rich Presence API
const std::string CONFIG_FILE = "sdvxrpc.ini";
const std::string DEFAULT_SERVER_URL = "https://x.ryu7w7.xyz";
const std::string RP_ENDPOINT = "/api/rp/lookup";

// Default URLs
const std::string IMG_DEFAULT = "https://jackets.ryu7w7.xyz/sdvx/jk_dummy.png";
const std::string IMG_PLAYING = "https://jackets.ryu7w7.xyz/sdvx/jk_dummy.png";
const std::string JACKET_BASE_URL = "https://jackets.ryu7w7.xyz/sdvx";

// --- FILE / CONFIG HELPERS ---
static std::string game_dir() {
  char path[MAX_PATH];
  if (GetModuleFileNameA(NULL, path, MAX_PATH) == 0)
    return "";
  std::string p(path);
  size_t slash = p.find_last_of("\\/");
  return slash == std::string::npos ? "" : p.substr(0, slash + 1);
}

static std::string read_text_file(const std::string &path) {
  std::ifstream f(path, std::ios::binary);
  if (!f)
    return "";
  return std::string(std::istreambuf_iterator<char>(f),
                     std::istreambuf_iterator<char>());
}

static void write_text_file(const std::string &path,
                            const std::string &content) {
  std::ofstream f(path, std::ios::binary);
  if (f)
    f << content;
}

static std::string trim_str(std::string s) {
  size_t a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos)
    return "";
  size_t b = s.find_last_not_of(" \t\r\n");
  return s.substr(a, b - a + 1);
}

static std::string ini_value(const std::string &content,
                             const std::string &key) {
  std::string needle = key + "=";
  size_t pos = 0;
  while ((pos = content.find(needle, pos)) != std::string::npos) {
    if (pos == 0 || content[pos - 1] == '\n' || content[pos - 1] == '\r') {
      size_t end = content.find_first_of("\r\n", pos);
      if (end == std::string::npos)
        end = content.size();
      return trim_str(content.substr(pos + needle.size(),
                                     end - pos - needle.size()));
    }
    pos += needle.size();
  }
  return "";
}

struct RPCConfig {
  std::string server_url = DEFAULT_SERVER_URL;
  std::string card_id = "";
  std::string player_name = ""; // optional nick used to locate the name buffer
  uintptr_t name_offset = 0;    // cached module-relative offset
};

static RPCConfig g_config;
static unsigned short g_udp_port = 46650; // sdvxrpc-bridge companion

// Extract <server>...</server> from an ea3-config.xml style document.
static std::string xml_server(const std::string &content) {
  size_t tag = content.find("<server");
  while (tag != std::string::npos) {
    size_t gt = content.find('>', tag);
    if (gt != std::string::npos) {
      size_t end = content.find("</server>", gt);
      if (end != std::string::npos) {
        std::string v = trim_str(content.substr(gt + 1, end - gt - 1));
        if (!v.empty())
          return v;
      }
      size_t url_attr = content.find("url=\"", tag);
      if (url_attr != std::string::npos && url_attr < gt) {
        size_t uend = content.find('"', url_attr + 5);
        if (uend != std::string::npos) {
          std::string v = content.substr(url_attr + 5, uend - url_attr - 5);
          if (!v.empty())
            return v;
        }
      }
    }
    tag = content.find("<server", tag + 7);
  }
  return "";
}

// Look for an eamuse server URL in a spice2x.cfg style document.
static std::string cfg_server(const std::string &content) {
  static const char *keys[] = {"eamuseserverurl", "eamuseurl", "eamuseserver",
                               "serverurl", "server"};
  size_t pos = 0;
  while (pos < content.size()) {
    size_t eol = content.find_first_of("\r\n", pos);
    if (eol == std::string::npos)
      eol = content.size();
    std::string line = content.substr(pos, eol - pos);
    pos = (eol < content.size()) ? eol + 1 : eol;
    size_t eq = line.find('=');
    if (eq == std::string::npos)
      continue;
    std::string key = trim_str(line.substr(0, eq));
    for (const char *k : keys) {
      if (key.size() == strlen(k) &&
          strnicmp(key.c_str(), k, key.size()) == 0) {
        std::string v = trim_str(line.substr(eq + 1));
        if (!v.empty())
          return v;
      }
    }
  }
  return "";
}

// Fully automatic server detection: game config first, then our default.
static std::string detect_server_url() {
  std::string url;
  url = xml_server(read_text_file(game_dir() + "data/ea3-config.xml"));
  if (url.empty())
    url = xml_server(read_text_file(game_dir() + "ea3-config.xml"));
  if (url.empty()) {
    std::string cfg = read_text_file(game_dir() + "spice2x.cfg");
    if (cfg.empty())
      cfg = read_text_file(game_dir() + "config/spice2x.cfg");
    url = cfg_server(cfg);
  }
  if (url.empty())
    return DEFAULT_SERVER_URL;
  if (url.find("://") == std::string::npos)
    url = "http://" + url;
  size_t scheme_end = url.find("://") + 3;
  size_t slash = url.find('/', scheme_end);
  if (slash != std::string::npos)
    url = url.substr(0, slash);
  return url;
}

// Fully automatic card detection: card0.txt, then -card0 command line arg.
static std::string detect_card_id() {
  std::string card = trim_str(read_text_file(game_dir() + "card0.txt"));
  if (!card.empty())
    return card;
  std::string cmdline = GetCommandLineA();
  std::string lower = cmdline;
  for (size_t i = 0; i < lower.size(); i++)
    lower[i] = (char)tolower((unsigned char)lower[i]);
  size_t p = lower.find("-card0");
  while (p != std::string::npos) {
    size_t arg_start = p + 6;
    while (arg_start < cmdline.size() &&
           (cmdline[arg_start] == ' ' || cmdline[arg_start] == '='))
      arg_start++;
    size_t arg_end = arg_start;
    while (arg_end < cmdline.size() &&
           cmdline[arg_end] != ' ' && cmdline[arg_end] != '\t')
      arg_end++;
    std::string v = trim_str(cmdline.substr(arg_start, arg_end - arg_start));
    if (!v.empty())
      return v;
    p = lower.find("-card0", p + 6);
  }
  return "";
}

static void load_config() {
  std::string content = read_text_file(game_dir() + CONFIG_FILE);
  if (!content.empty()) {
    std::string v = ini_value(content, "server_url");
    g_config.server_url = v.empty() ? detect_server_url() : v;
    v = ini_value(content, "card_id");
    g_config.card_id = v.empty() ? detect_card_id() : v;
    g_config.player_name = ini_value(content, "player_name");
    v = ini_value(content, "name_offset");
    if (!v.empty()) {
      try {
        g_config.name_offset = (uintptr_t)std::stoull(v, nullptr, 0);
      } catch (...) {
        g_config.name_offset = 0;
      }
    }
    v = ini_value(content, "udp_port");
    if (!v.empty()) {
      try {
        g_udp_port = (unsigned short)std::stoi(v);
      } catch (...) {
      }
    }
  } else {
    g_config.server_url = detect_server_url();
    g_config.card_id = detect_card_id();
  }
  if (!g_config.server_url.empty() && g_config.server_url.back() == '/')
    g_config.server_url.pop_back();
}

static void save_config() {
  std::string out;
  out += "server_url=" + g_config.server_url + "\n";
  out += "card_id=" + g_config.card_id + "\n";
  out += "player_name=" + g_config.player_name + "\n";
  char buf[32];
  snprintf(buf, sizeof(buf), "name_offset=0x%llx\n",
           (unsigned long long)g_config.name_offset);
  out += buf;
  write_text_file(game_dir() + CONFIG_FILE, out);
}

struct TargetRPC {
  std::string state;
  std::string details;
  std::string large_image;
  std::string large_text;
  std::string small_image;
  std::string small_text;
  long long start_time;

  bool operator!=(const TargetRPC &other) const {
    return state != other.state || details != other.details ||
           large_image != other.large_image || large_text != other.large_text ||
           small_image != other.small_image || small_text != other.small_text ||
           start_time != other.start_time;
  }
  bool operator==(const TargetRPC &other) const { return !(*this != other); }
};

TargetRPC desired_rpc;
TargetRPC last_sent_rpc;
std::mutex rpc_mutex;

DiscordIPC rpc(CLIENT_ID);

std::string get_safe_string(const std::string &text) {
  if (text.empty())
    return "...";
  if (text.length() < 2)
    return text + " ";
  return text;
}

std::string sjis_to_utf8(const std::string &sjis) {
  if (sjis.empty())
    return "";
  int wlen = MultiByteToWideChar(932, 0, sjis.c_str(), -1, NULL, 0);
  if (wlen == 0)
    return sjis;
  std::vector<wchar_t> wbuf(wlen);
  MultiByteToWideChar(932, 0, sjis.c_str(), -1, &wbuf[0], wlen);

  int ulen = WideCharToMultiByte(CP_UTF8, 0, &wbuf[0], -1, NULL, 0, NULL, NULL);
  if (ulen == 0)
    return sjis;
  std::vector<char> ubuf(ulen);
  WideCharToMultiByte(CP_UTF8, 0, &wbuf[0], -1, &ubuf[0], ulen, NULL, NULL);

  return std::string(&ubuf[0]);
}

std::string utf8_to_sjis(const std::string &utf8) {
  if (utf8.empty())
    return "";
  int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, NULL, 0);
  if (wlen == 0)
    return utf8;
  std::vector<wchar_t> wbuf(wlen);
  MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, &wbuf[0], wlen);

  int slen = WideCharToMultiByte(932, 0, &wbuf[0], -1, NULL, 0, NULL, NULL);
  if (slen == 0)
    return utf8;
  std::vector<char> sbuf(slen);
  WideCharToMultiByte(932, 0, &wbuf[0], -1, &sbuf[0], slen, NULL, NULL);

  return std::string(&sbuf[0]);
}

// --- MEMORY NAME SCAN (self-scan of soundvoltex.dll) ---
static uintptr_t module_image_size(HMODULE hMod) {
  PIMAGE_DOS_HEADER dos = (PIMAGE_DOS_HEADER)hMod;
  if (dos == NULL || dos->e_magic != IMAGE_DOS_SIGNATURE)
    return 0;
  PIMAGE_NT_HEADERS nt = (PIMAGE_NT_HEADERS)((BYTE *)hMod + dos->e_lfanew);
  if (nt->Signature != IMAGE_NT_SIGNATURE)
    return 0;
  return nt->OptionalHeader.SizeOfImage;
}

// Searches writable sections for a null-terminated SJIS string.
// Returns module-relative offset, or 0 if not found.
static uintptr_t scan_module_for_name(const std::string &sjis) {
  HMODULE hMod = GetModuleHandleW(L"soundvoltex.dll");
  if (hMod == NULL || sjis.empty())
    return 0;
  uintptr_t base = (uintptr_t)hMod;
  uintptr_t image_size = module_image_size(hMod);
  if (image_size == 0)
    return 0;

  PIMAGE_DOS_HEADER dos = (PIMAGE_DOS_HEADER)base;
  PIMAGE_NT_HEADERS nt = (PIMAGE_NT_HEADERS)(base + dos->e_lfanew);
  PIMAGE_SECTION_HEADER sec = IMAGE_FIRST_SECTION(nt);
  size_t nlen = sjis.size();

  for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++) {
    if (!(sec[i].Characteristics & IMAGE_SCN_MEM_WRITE))
      continue;
    uintptr_t start = base + sec[i].VirtualAddress;
    size_t sec_size = sec[i].Misc.VirtualSize;
    if (start + sec_size > base + image_size)
      sec_size = image_size - (start - base);
    for (size_t off = 0; off + nlen < sec_size; off++) {
      if (memcmp((void *)(start + off), sjis.c_str(), nlen) == 0 &&
          *(char *)(start + off + nlen) == '\0')
        return sec[i].VirtualAddress + (uintptr_t)off;
    }
  }
  return 0;
}

// --- RyuNET HTTP LOOKUP ---
static bool http_get(const std::string &url, std::string &out,
                     DWORD timeout_ms = 8000) {
  out.clear();
  std::wstring wurl(url.begin(), url.end());
  URL_COMPONENTS uc;
  ZeroMemory(&uc, sizeof(uc));
  uc.dwStructSize = sizeof(uc);
  wchar_t scheme[16] = {0}, host[256] = {0}, path[2048] = {0};
  uc.lpszScheme = scheme;
  uc.dwSchemeLength = 16;
  uc.lpszHostName = host;
  uc.dwHostNameLength = 256;
  uc.lpszUrlPath = path;
  uc.dwUrlPathLength = 2048;
  if (!WinHttpCrackUrl(wurl.c_str(), (DWORD)wurl.size(), 0, &uc))
    return false;

  HINTERNET hSession = WinHttpOpen(L"sdvxrpc/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                   WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  if (!hSession)
    return false;

  bool ok = false;
  HINTERNET hConnect = WinHttpConnect(hSession, host, uc.nPort, 0);
  if (hConnect) {
    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hReq = WinHttpOpenRequest(hConnect, L"GET", path, NULL,
                                        WINHTTP_NO_REFERER,
                                        WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (hReq) {
      WinHttpSetTimeouts(hReq, timeout_ms, timeout_ms, timeout_ms, timeout_ms);
      std::wstring headers =
          L"User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
          L"AppleWebKit/537.36 (KHTML, like Gecko) Chrome/124.0.0.0 "
          L"Safari/537.36\r\n"
          L"Accept: application/json";
      if (WinHttpSendRequest(hReq, headers.c_str(), (DWORD)headers.length(),
                             WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
          WinHttpReceiveResponse(hReq, NULL)) {
        DWORD status = 0, slen = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE |
                                      WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &slen,
                            WINHTTP_NO_HEADER_INDEX);
        if (status == 200) {
          char buf[4096];
          DWORD read = 0;
          while (WinHttpReadData(hReq, buf, sizeof(buf), &read) && read > 0) {
            out.append(buf, read);
            read = 0;
          }
          ok = true;
        }
      }
      WinHttpCloseHandle(hReq);
    }
    WinHttpCloseHandle(hConnect);
  }
  WinHttpCloseHandle(hSession);
  return ok;
}

static std::string json_string(const std::string &json, const std::string &key) {
  std::string needle = "\"" + key + "\"";
  size_t p = json.find(needle);
  if (p == std::string::npos)
    return "";
  size_t c = json.find(':', p + needle.size());
  if (c == std::string::npos)
    return "";
  size_t a = json.find('"', c + 1);
  if (a == std::string::npos)
    return "";
  size_t b = json.find('"', a + 1);
  if (b == std::string::npos)
    return "";
  return json.substr(a + 1, b - a - 1);
}

static long long json_int(const std::string &json, const std::string &key) {
  std::string needle = "\"" + key + "\"";
  size_t p = json.find(needle);
  if (p == std::string::npos)
    return -1;
  size_t c = json.find(':', p + needle.size());
  if (c == std::string::npos)
    return -1;
  try {
    return std::stoll(json.substr(c + 1));
  } catch (...) {
    return -1;
  }
}

// --- UDP BRIDGE ---
// Broadcasts the presence to 127.0.0.1:46650, where the sdvxrpc-bridge
// companion (Linux: native Discord via Unix socket, also works on Windows)
// forwards it to Discord.
static SOCKET bridge_socket = INVALID_SOCKET;
static sockaddr_in bridge_addr;

static bool bridge_init() {
  if (bridge_socket != INVALID_SOCKET)
    return true;
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    return false;
  bridge_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (bridge_socket == INVALID_SOCKET)
    return false;
  bridge_addr.sin_family = AF_INET;
  bridge_addr.sin_port = htons(g_udp_port);
  bridge_addr.sin_addr.s_addr = inet_addr("127.0.0.1");
  return true;
}

static std::string json_escape(const std::string &s) {
  std::string out;
  for (size_t i = 0; i < s.size(); i++) {
    char c = s[i];
    if (c == '\\' || c == '"')
      out += '\\';
    if (c == '\n') {
      out += "\\n";
      continue;
    }
    out += c;
  }
  return out;
}

static void bridge_send(const TargetRPC &t) {
  if (!bridge_init())
    return;
  char buf[2048];
  int n = snprintf(
      buf, sizeof(buf),
      "{\"client_id\":\"%s\",\"state\":\"%s\",\"details\":\"%s\","
      "\"large_image\":\"%s\",\"large_text\":\"%s\","
      "\"small_image\":\"%s\",\"small_text\":\"%s\",\"start\":%lld}",
      CLIENT_ID.c_str(), json_escape(t.state).c_str(),
      json_escape(t.details).c_str(), json_escape(t.large_image).c_str(),
      json_escape(t.large_text).c_str(), json_escape(t.small_image).c_str(),
      json_escape(t.small_text).c_str(), (long long)t.start_time);
  sendto(bridge_socket, buf, n, 0, (sockaddr *)&bridge_addr,
         sizeof(bridge_addr));
}

std::string get_image_key(const std::string &state) {
  if (state == "Menu" || state == "Selecting")
    return IMG_MENU;
  if (state == "Playing")
    return IMG_PLAYING.empty() ? IMG_MENU : IMG_PLAYING;
  return IMG_DEFAULT.empty() ? IMG_MENU : IMG_DEFAULT;
}

long long get_time_sec() { return std::time(nullptr); }

// --- STATE ---
struct SongData {
  std::string title;
};

std::string dynamic_player_name = "";
std::mutex name_mutex;
std::map<int, SongData> song_map;
std::mutex song_map_mutex;

// RyuNET API state
std::string api_player_name = "";
std::string api_volforce_text = "";
std::mutex api_mutex;
static uintptr_t discovered_name_offset = 0;

// Core State
std::string current_song = "...";
std::string current_song_id = "";
std::string current_jacket_path = "";
std::string current_state = "Menu";
std::string play_mode = "";
std::string active_event = "";
std::string sub_menu = "";
long long start_time = 0;
long long session_start_time = 0;
static uintptr_t game_module_base = 0;

static void update_dynamic_player_name() {
  if (game_module_base == 0) {
    game_module_base = (uintptr_t)GetModuleHandleW(L"soundvoltex.dll");
    if (game_module_base == 0)
      return;
  }

  // Try to locate the live name buffer (writable section) when we know a
  // target nick: the configured one first, otherwise the server's.
  if (discovered_name_offset == 0) {
    std::string target;
    {
      std::lock_guard<std::mutex> lock(api_mutex);
      target = g_config.player_name.empty() ? api_player_name
                                            : g_config.player_name;
    }
    if (!target.empty()) {
      uintptr_t found = scan_module_for_name(utf8_to_sjis(target));
      if (found != 0) {
        discovered_name_offset = found;
        g_config.name_offset = found;
        save_config();
      }
    }
  }

  uintptr_t offset = discovered_name_offset != 0
                         ? discovered_name_offset
                         : PLAYER_NAME_OFFSET_HINT;

  // The offset is relative to soundvoltex.dll base
  const char *rawName =
      reinterpret_cast<const char *>(game_module_base + offset);
  if (rawName == nullptr)
    return;

  // Read safely (internal memory access)
  std::string raw = "";
  try {
    // Names are usually up to 12-16 chars. We'll stop at null terminator.
    for (int i = 0; i < 16; i++) {
      char c = rawName[i];
      if (c == '\0')
        break;
      raw += c;
    }
  } catch (...) {
    return;
  }

  if (raw.empty() || raw == "..." || raw == "GUEST" || raw == "NONAME")
    return;

  // Convert to UTF-8 (names might be SJIS)
  std::string converted = sjis_to_utf8(raw);

  // Simple sanitize
  converted.erase(0, converted.find_first_not_of(" \t\r\n"));
  converted.erase(converted.find_last_not_of(" \t\r\n") + 1);

  if (!converted.empty() && converted != dynamic_player_name) {
    std::lock_guard<std::mutex> lock(name_mutex);
    dynamic_player_name = converted;
  }
}

// Fetch name + VolForce from the RyuNET Rich Presence endpoint.
void update_presence();
static void poll_ryunet() {
  if (g_config.card_id.empty())
    return;
  std::string url = g_config.server_url + RP_ENDPOINT + "?cid=" +
                    g_config.card_id;
  std::string body;
  if (!http_get(url, body))
    return;

  std::string new_name = json_string(body, "name");
  long long vf = json_int(body, "volforce");
  std::string new_vf;
  if (vf >= 0) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%.3f", (double)vf / 1000.0);
    new_vf = buf;
  }

  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(api_mutex);
    if (!new_name.empty() && new_name != api_player_name) {
      api_player_name = new_name;
      changed = true;
    }
    if (!new_vf.empty() && new_vf != api_volforce_text) {
      api_volforce_text = new_vf;
      changed = true;
    }
  }
  if (changed)
    update_presence();
}

void rpc_updater_thread() {
  while (true) {
    TargetRPC target;
    bool changed = false;

    {
      std::lock_guard<std::mutex> lock(rpc_mutex);
      if (desired_rpc != last_sent_rpc) {
        target = desired_rpc;
        changed = true;
      }
    }

    if (changed) {
      // Rate limit logic from Nabla
      // Major changes: Playing status change, results, or menu change
      // Minor changes: Song scrolling (same state/details)

      bool is_major =
          (target.state.find("Playing:") != std::string::npos &&
           last_sent_rpc.state.find("Playing:") == std::string::npos) ||
          (target.state.find("Result:") != std::string::npos &&
           last_sent_rpc.state.find("Result:") == std::string::npos) ||
          (target.state != last_sent_rpc.state &&
           target.state.find("Selecting:") == std::string::npos);

      if (!is_major && !last_sent_rpc.state.empty()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
      }

      // Re-check target after potential sleep
      {
        std::lock_guard<std::mutex> lock(rpc_mutex);
        if (target == desired_rpc || is_major) {
          rpc.SetActivity(target.state, target.details, target.large_image,
                          target.large_text, target.small_image,
                          target.small_text, target.start_time);
          last_sent_rpc = target;
          bridge_send(target);
        }
      }
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    static int name_check_counter = 0;
    static int api_poll_counter = 0;
    static int bridge_heartbeat = 0;
    if (++api_poll_counter >= 600) { // Every 60 seconds
      poll_ryunet();
      api_poll_counter = 0;
    }
    if (++name_check_counter >= 50) { // Every 5 seconds
      update_dynamic_player_name();
      name_check_counter = 0;
    }
    if (++bridge_heartbeat >= 300) { // Every 30 seconds (re-sync bridge)
      bridge_heartbeat = 0;
      TargetRPC last;
      {
        std::lock_guard<std::mutex> lock(rpc_mutex);
        last = last_sent_rpc;
      }
      if (!last.state.empty() || !last.details.empty())
        bridge_send(last);
    }
  }
}

void update_presence() {
  TargetRPC next;
  next.large_image = get_image_key(current_state);
  next.start_time = session_start_time;

  if (current_state == "Playing" || current_state == "Results") {
    if (!current_jacket_path.empty() && !JACKET_BASE_URL.empty()) {
      next.large_image = JACKET_BASE_URL + "/" + current_jacket_path;
    } else if (JACKET_BASE_URL.empty()) {
      next.large_image = IMG_MENU;
    }
  }

  if (play_mode == "Megamix Battle") {
    next.large_image = IMG_MENU;
  }

  std::string display_name;
  std::string vf_text;
  {
    std::lock_guard<std::mutex> lock(name_mutex);
    display_name =
        dynamic_player_name.empty() ? DEFAULT_PLAYER_NAME : dynamic_player_name;
  }
  {
    std::lock_guard<std::mutex> lock(api_mutex);
    if (display_name == DEFAULT_PLAYER_NAME && !api_player_name.empty())
      display_name = api_player_name;
    vf_text = api_volforce_text;
  }

  // Name and VolForce together in the tooltip.
  std::string name_with_vf = display_name;
  if (!vf_text.empty())
    name_with_vf += " \xC2\xB7 VF " + vf_text;

  next.small_image = IMG_MENU;
  next.small_text = get_safe_string(name_with_vf);

  if (current_state == "Playing") {
    next.details = play_mode.empty() ? "Playing" : play_mode;
    if (!active_event.empty())
      next.details = active_event;

    next.state = "Playing: " + current_song;
    if (current_song == "Browsing..." || current_song == "...")
      next.state = "Loading...";
    next.large_text = get_safe_string(current_song);

    if (play_mode == "Megamix Battle") {
      next.details = "Megamix Battle";
      next.state = "Playing";
      next.large_text = "Megamix Battle";
      next.small_image = "";
      next.small_text = "";
    }
  } else if (current_state == "Selecting") {
    next.details = play_mode.empty() ? "Selecting Song" : play_mode;
    if (!active_event.empty())
      next.details = active_event;

    next.state = "Selecting: " + current_song;
    if (current_song == "Browsing..." || current_song == "...")
      next.state = "Choosing Song...";
    next.large_text = name_with_vf;

    if (play_mode == "Megamix Battle") {
      next.details = "Megamix Battle";
      next.state = "Selecting Tracks";
    }
    next.small_image = "";
    next.small_text = "";
  } else if (current_state == "Results") {
    next.details = play_mode.empty() ? "Results" : play_mode;
    if (!active_event.empty())
      next.details = active_event;

    next.state = "Result: " + current_song;
    next.large_text = get_safe_string(current_song);

    if (play_mode == "Megamix Battle") {
      next.details = "Megamix Battle";
      next.state = "Result";
      next.large_text = "Megamix Battle";
    }
    next.small_image = "";
    next.small_text = "";
  } else if (current_state == "TotalResults") {
    next.state = "Session Results";
    next.details = get_safe_string(play_mode.empty() ? "SDVX" : play_mode);
    next.large_image = IMG_MENU;
    next.large_text = name_with_vf;
    next.small_image = "";
    next.small_text = "";
  } else /* Menu */ {
    next.state = get_safe_string(sub_menu.empty() ? "In Menu" : sub_menu);
    next.details = get_safe_string(play_mode.empty() ? "SDVX" : play_mode);
    next.large_image = IMG_MENU;
    next.large_text = name_with_vf;
    next.small_image = "";
    next.small_text = "";
  }

  {
    std::lock_guard<std::mutex> lock(rpc_mutex);
    desired_rpc = next;
  }
}

void parse_xml_file(const std::string &xml_path) {
  static const std::regex rx_title("<title_name.*?>(.*?)</title_name>");
  std::ifstream file(xml_path, std::ios::binary);
  if (!file.is_open())
    return;
  std::string content((std::istreambuf_iterator<char>(file)),
                      std::istreambuf_iterator<char>());

  bool is_utf8 = (content.find("encoding=\"UTF-8\"") != std::string::npos ||
                  content.find("encoding=\"utf-8\"") != std::string::npos);

  size_t pos = 0;
  while ((pos = content.find("<music id=\"", pos)) != std::string::npos) {
    size_t end_pos = content.find("</music>", pos);
    if (end_pos == std::string::npos)
      break;

    std::string block = content.substr(pos, end_pos - pos);

    // Extract ID
    size_t id_end = block.find("\"", 11);
    int id = 0;
    try {
      id = std::stoi(block.substr(11, id_end - 11));
    } catch (...) {
      pos = end_pos;
      continue;
    }

    // Extract Title
    std::smatch m_title;
    std::string title;
    if (std::regex_search(block, m_title, rx_title)) {
      title = m_title[1];
      title.erase(0, title.find_first_not_of(" \t\r\n"));
      title.erase(title.find_last_not_of(" \t\r\n") + 1);
      if (!is_utf8)
        title = sjis_to_utf8(title);
    } else {
      title = std::to_string(id);
    }

    SongData sd;
    sd.title = title;

    {
      std::lock_guard<std::mutex> lock(song_map_mutex);
      song_map[id] = sd;
    }
    pos = end_pos;
  }
}

// All possible music db locations (relative to the game directory).
static std::vector<std::string> candidate_db_paths() {
  std::vector<std::string> rel = {
      "data/others/music_db.xml",
      "../data/others/music_db.xml",
      "others/music_db.xml",
      "music_db.xml",
      "data_mods/omnimix/others/music_db.merged.xml",
      "data_mods/ryunet_custom/others/music_db.merged.xml",
      "../data_mods/omnimix/others/music_db.merged.xml",
      "../data_mods/ryunet_custom/others/music_db.merged.xml",
      "omnimix/others/music_db.merged.xml",
      "music_db.merged.xml"};

  // Any mod folder: data_mods/<mod>/others/music_db.merged.xml
  WIN32_FIND_DATAA fd;
  HANDLE hFind = FindFirstFileA("data_mods/*", &fd);
  if (hFind != INVALID_HANDLE_VALUE) {
    do {
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        rel.push_back(std::string("data_mods/") + fd.cFileName +
                      "/others/music_db.merged.xml");
      }
    } while (FindNextFileA(hFind, &fd));
    FindClose(hFind);
  }

  std::vector<std::string> out;
  std::string gd = game_dir();
  if (!gd.empty())
    for (const auto &p : rel)
      out.push_back(gd + p);
  for (const auto &p : rel)
    out.push_back(p);
  return out;
}

void load_song_map_thread() {
  for (int attempt = 0; attempt < 60; attempt++) { // retry up to ~5 min
    {
      std::lock_guard<std::mutex> lock(song_map_mutex);
      if (!song_map.empty())
        return;
    }

    bool any_parsed = false;
    for (const auto &p : candidate_db_paths()) {
      if (std::ifstream(p).good()) {
        parse_xml_file(p);
        any_parsed = true;
      }
    }

    {
      std::lock_guard<std::mutex> lock(song_map_mutex);
      if (!song_map.empty())
        return;
    }
    if (!any_parsed)
      std::this_thread::sleep_for(std::chrono::seconds(5));
    else
      return;
  }
}

static void parse_line(const std::string &line) {
  static const std::regex rx_song("music/(\\d+)_");
  static const std::regex rx_card("([0-9A-Fa-f]{16})");

  // 0. Auto-detect card id from the game log (last resort, e.g. no card0.txt)
  if (g_config.card_id.empty() &&
      (line.find("card") != std::string::npos ||
       line.find("Card") != std::string::npos ||
       line.find("CARD") != std::string::npos)) {
    std::smatch m_card;
    if (std::regex_search(line, m_card, rx_card)) {
      g_config.card_id = m_card[1];
      poll_ryunet();
    }
  }

  // 1. Detect Play Mode
  if (line.find("ea3_report_posev") != std::string::npos &&
      line.find("/coin/kfc_game_s_") != std::string::npos) {
    std::string new_mode;
    if (line.find("light") != std::string::npos)
      new_mode = "Light Start";
    else if (line.find("standard_plus") != std::string::npos)
      new_mode = "Normal Start";
    else if (line.find("standard") != std::string::npos)
      new_mode = "Normal Start";
    else if (line.find("premium") != std::string::npos)
      new_mode = "Premium Time";
    else if (line.find("blaster") != std::string::npos)
      new_mode = "Blaster Start";
    else if (line.find("paradise") != std::string::npos)
      new_mode = "Paradise Start";
    else if (line.find("arena") != std::string::npos)
      new_mode = "Arena Battle";
    else if (line.find("megamix") != std::string::npos)
      new_mode = "Megamix Battle";

    if (!new_mode.empty()) {
      play_mode = new_mode;
    }
  }

  // 2. Detect Hexa Diver
  if (line.find("LoadingIFS") != std::string::npos &&
      line.find("hexa_diver") != std::string::npos &&
      line.find("blue") != std::string::npos) {
    if (active_event != "Hexa Diver") {
      active_event = "Hexa Diver";
      current_song = "Browsing...";
      current_state = "Selecting";
      update_presence();
    }
  }
  if (line.find("LoadingIFS") != std::string::npos &&
      line.find("ver06/ms_sel") != std::string::npos) {
    if (active_event == "Hexa Diver")
      active_event = "";
  }

  // 3. Detect Song & Difficulty from Images securely
  if (line.find("Loading /data/music/") != std::string::npos &&
      line.find(".png") != std::string::npos) {

    std::smatch match_song;
    if (std::regex_search(line, match_song, rx_song)) {
      std::string sid_str = match_song[1];
      size_t png_pos = line.find(".png");

      // Select-screen backgrounds (_b.png) load asynchronously and can arrive
      // late (after play already started) or belong to the next queued track.
      // Never let them change the song while gameplay is running.
      bool is_bg_load = line.find("_b.png") != std::string::npos;
      if (is_bg_load && current_state == "Playing")
        return;
      if (is_bg_load || current_state == "Playing" ||
          active_event == "Hexa Diver") {
        current_song_id = sid_str;
        if (png_pos > 0 &&
            line.find("Loading /data/music/") != std::string::npos) {
          current_jacket_path = line.substr(
              line.find("Loading /data/music/") + 20,
              (png_pos + 4) - (line.find("Loading /data/music/") + 20));
        }
      }

      // D. Push Notification Array safely
      if (is_bg_load || current_state == "Playing") {
        try {
          int sid = std::stoi(sid_str);
          std::string song_name;
          {
            std::lock_guard<std::mutex> lock(song_map_mutex);
            song_name =
                song_map.count(sid) ? song_map[sid].title : std::to_string(sid);
          }
          if (song_name != current_song || current_state == "Playing") {
            current_song = song_name;
            update_presence();
          }
        } catch (...) {
        }
      }
    }
  }

  if (line.find("in MUSICSELECT") != std::string::npos) {
    if (active_event == "Hexa Diver" &&
        line.find("ms_sel") != std::string::npos)
      active_event = "";
    if (current_state != "Selecting") {
      current_state = "Selecting";
      if (current_song == "..." && active_event != "Hexa Diver")
        current_song = "Browsing...";

      update_presence();
    }
  }

  if (line.find("in ALTERNATIVE_GAME_SCENE") != std::string::npos ||
      line.find("in MEGAMIX_GAME_SCENE") != std::string::npos ||
      line.find("in MEGAMIX_BATTLE") != std::string::npos ||
      line.find("in BATTLE_GAME_SCENE") != std::string::npos ||
      line.find("in AUTOMATION_GAME_SCENE") != std::string::npos ||
      line.find("in ARENA_GAME_SCENE") != std::string::npos ||
      line.find("game_bg/") != std::string::npos) {
    if (current_state != "Playing") {
      current_state = "Playing";
      start_time = get_time_sec();
      update_presence();
    }
  }

  if (line.find("in RESULT_SCENE") != std::string::npos) {
    if (current_state != "Results") {
      current_state = "Results";
      update_presence();
    }
  }

  if (line.find("in T_RESULT_SCENE") != std::string::npos) {
    if (current_state != "TotalResults") {
      current_state = "TotalResults";
      sub_menu = "";
      update_presence();
    }
  }

  if (line.find("in MYROOM_SCENE") != std::string::npos ||
      line.find("MY_ROOM") != std::string::npos) {
    if (current_state != "MyRoom") {
      current_state = "MyRoom";
      sub_menu = "My Room";
      update_presence();
    }
  }

  if (line.find("in GAMEOVER") != std::string::npos ||
      line.find("in CARD_OUT_SCENE") != std::string::npos ||
      line.find("in TITLEDEMO") != std::string::npos) {
    if (current_state != "Menu") {
      current_state = "Menu";
      play_mode = "";
      active_event = "";
      sub_menu = "";
      current_song_id = "";
      current_jacket_path = "";
      start_time = get_time_sec();
      update_presence();
    }
  }

  if (current_state == "Menu" && line.find("in ") != std::string::npos) {
    if (line.find("GENERATOR") != std::string::npos) {
      sub_menu = "Card Generator";
      update_presence();
    } else if (line.find("SKILL_ANALYZER") != std::string::npos) {
      sub_menu = "Skill Analyzer";
      update_presence();
    } else if (line.find("CREW_SELECT") != std::string::npos ||
               line.find("CREW") != std::string::npos) {
      sub_menu = "Crew Selection";
      update_presence();
    }
  }
}

// Redirect stdout to our pipe
HANDLE hOriginalStdout = NULL;
HANDLE hReadPipe = NULL;
HANDLE hWritePipe = NULL;

void log_reader_thread() {
  char buffer[4096];
  DWORD bytesRead;

  load_config();
  // Connect to Discord
  rpc.Connect();

  std::thread(load_song_map_thread).detach();
  std::thread(rpc_updater_thread).detach();

  poll_ryunet();

  start_time = get_time_sec();
  session_start_time = start_time;
  update_presence();

  std::string line_buffer;

  while (ReadFile(hReadPipe, buffer, sizeof(buffer) - 1, &bytesRead, NULL)) {
    if (bytesRead == 0)
      continue;
    buffer[bytesRead] = '\0';

    // Pass through to original stdout if there was one
    if (hOriginalStdout && hOriginalStdout != INVALID_HANDLE_VALUE &&
        hOriginalStdout != hWritePipe) {
      DWORD written;
      WriteFile(hOriginalStdout, buffer, bytesRead, &written, NULL);
    }

    line_buffer += buffer;
    size_t pos_nl = 0;
    while ((pos_nl = line_buffer.find('\n')) != std::string::npos) {
      std::string line = line_buffer.substr(0, pos_nl);
      line_buffer.erase(0, pos_nl + 1);

      // Remove \r if present
      if (!line.empty() && line.back() == '\r')
        line.pop_back();

      parse_line(line);
    }
  }
}

void setup_stdout_hook() {
  // Save original stdout
  hOriginalStdout = GetStdHandle(STD_OUTPUT_HANDLE);

  SECURITY_ATTRIBUTES sa;
  sa.nLength = sizeof(SECURITY_ATTRIBUTES);
  sa.bInheritHandle = TRUE;
  sa.lpSecurityDescriptor = NULL;

  if (!CreatePipe(&hReadPipe, &hWritePipe, &sa, 0)) {
    return;
  }

  SetStdHandle(STD_OUTPUT_HANDLE, hWritePipe);
  SetStdHandle(STD_ERROR_HANDLE, hWritePipe);

  // Some programs use C runtime stdout instead of standard handles directly.
  int fd = _open_osfhandle((intptr_t)hWritePipe, _O_TEXT);
  if (fd != -1) {
    FILE *fp = _fdopen(fd, "w");
    if (fp) {
      *stdout = *fp;
      *stderr = *fp;
      setvbuf(stdout, NULL, _IONBF, 0);
      setvbuf(stderr, NULL, _IONBF, 0);
    }
  }

  std::thread(log_reader_thread).detach();
}

#ifndef TEST_MODE
BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call,
                      LPVOID lpReserved) {
  switch (ul_reason_for_call) {
  case DLL_PROCESS_ATTACH:
    DisableThreadLibraryCalls(hModule);
    setup_stdout_hook();
    break;
  case DLL_THREAD_ATTACH:
  case DLL_THREAD_DETACH:
  case DLL_PROCESS_DETACH:
    break;
  }
  return TRUE;
}
#endif
