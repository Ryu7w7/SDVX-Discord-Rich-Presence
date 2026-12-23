#include <winsock2.h>
#include "discord_ipc.h"
#include <algorithm>
#include <cctype>
#include <functional>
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

// Cuts a UTF-8 string to at most max_chars code points (adds "...").
static std::string clip_text(const std::string &s, size_t max_chars = 128) {
  size_t chars = 0, i = 0, cut = std::string::npos;
  while (i < s.size()) {
    if (chars == max_chars - 3 && cut == std::string::npos)
      cut = i;
    unsigned char c = (unsigned char)s[i];
    i += (c < 0x80) ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : 4;
    if (++chars > max_chars)
      return s.substr(0, cut) + "...";
  }
  return s;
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
// Chart slots follow the game's chart files: <id>_<name>_<slot><letter>.vox
// 1 NOV, 2 ADV, 3 EXH, 4 INF/GRV/HVN/VVD/XCD/NBL (by inf_ver), 5 MXM, 6 ULT.
// music_type sent to the server is slot - 1.
struct SongData {
  std::string title;
  int difnum[7] = {}; // per slot, level * 10 (e.g. 175 = 17.5)
  int inf_ver = 0;
};

// Every piece of presence state below is touched by the log reader thread,
// the updater thread and (through the hooks) game threads: guard it.
static std::recursive_mutex state_mx;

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

// Last scene the game switched to, and whether a player is logged in
// (card or guest). Demo plays happen only outside a session.
static std::string current_scene = "";
static bool in_session = false;

// Chart being played, as reported by the hooks (0 / -1 when unknown)
static int chart_lock_mid = -1;
static int current_diff_slot = 0;
static std::string current_diff_label = "";
// Player data read from the game's own network traffic (any server)
static std::string hook_player_name = "";
static std::string hook_volforce_text = "";

void update_presence();

// --- GAME HOOKS (network independent) ---
// soundvoltex.dll imports avs2-core.dll (AVS 2.17) functions by ordinal. We
// swap a few entries of its import table to see, already decoded, what the
// game reads from / sends to whatever e-amusement server it uses, and which
// chart file it opens. No code patching and no game offsets, so game updates
// don't break it (AVS 2.17.3 has been the same build since 2018).
namespace hooks {
typedef void *(*fs_open_t)(const char *, uint16_t, int);
typedef void *(*node_create_t)(void *, void *, int, const char *, uint64_t,
                               uint64_t, uint64_t, uint64_t);
typedef int (*node_refer_t)(void *, void *, const char *, int, void *,
                            uint32_t);
typedef void *(*node_trav_t)(void *, int);
typedef void (*node_name_t)(void *, char *, int);

// AVS 2.17 x64 ordinals (bemanitools import_64_1700_avs.def)
const WORD ORD_FS_OPEN = 79;
const WORD ORD_NODE_CREATE = 163;
const WORD ORD_NODE_TRAVERSAL = 167;
const WORD ORD_NODE_NAME = 168;
const WORD ORD_NODE_REFER = 176;
const int PROP_TYPE_STR = 0x0b;
const int TRAVERSE_PARENT = 0;

static fs_open_t o_fs_open;
static node_create_t o_node_create;
static node_refer_t o_node_refer;
static node_trav_t p_trav;
static node_name_t p_name;
static volatile bool active = false;

static std::mutex mx;
static std::string player_name; // raw, game charset
// Per chart, key (mid << 3 | type). The game does not trust the VF a server
// sends: it recomputes it from the best score/grade/clear and keeps the lower
// of both (soundvoltex.dll, CMusicRecordGameData). We do the same.
struct ChartRec {
  uint32_t server_vf = 0;
  uint32_t score = 0;
  int clear = 0;
  int grade = 0;
  uint32_t played_vf = 0; // VF the game itself reported in sv7_save_m
};
static std::map<uint32_t, ChartRec> chart_vf;
static bool name_dirty = false, vf_dirty = false, chart_dirty = false,
            result_dirty = false;
static int chart_mid = -1, chart_slot = 0;
static std::string chart_folder;
static uint32_t track_mid = 0, track_type = 0;
static int track_fields = 0;

static bool node_is(void *node, const char *name) {
  if (node == nullptr)
    return false;
  char buf[32] = {0};
  p_name(node, buf, sizeof(buf) - 1);
  return strcmp(buf, name) == 0;
}

static void *parent_of(void *node) {
  return node == nullptr ? nullptr : p_trav(node, TRAVERSE_PARENT);
}

// Chart file opened at song start: /data/music/<id>_<name>/<...>_<slot><x>.vox
static void *h_fs_open(const char *path, uint16_t mode, int flags) {
  if (path != nullptr) {
    size_t n = strlen(path);
    const char *m = strstr(path, "/music/");
    if (n > 12 && m != nullptr && memcmp(path + n - 4, ".vox", 4) == 0 &&
        path[n - 7] == '_' && isdigit((unsigned char)path[n - 6]) &&
        isalpha((unsigned char)path[n - 5]) && isdigit((unsigned char)m[7])) {
      int mid = atoi(m + 7);
      int slot = path[n - 6] - '0';
      const char *folder_end = strchr(m + 7, '/');
      if (mid > 0 && slot >= 1 && slot <= 6 && folder_end != nullptr) {
        std::lock_guard<std::mutex> lock(mx);
        chart_mid = mid;
        chart_slot = slot;
        chart_folder.assign(m + 7, folder_end - (m + 7));
        chart_dirty = true;
      }
    }
  }
  return o_fs_open(path, mode, flags);
}

// Responses: profile name (sv7_load) and per-chart VF (sv7_load_m)
static int h_node_refer(void *prop, void *node, const char *path, int type,
                        void *buf, uint32_t size) {
  int r = o_node_refer(prop, node, path, type, buf, size);
  if (path == nullptr || buf == nullptr)
    return r;
  if (type == PROP_TYPE_STR && strcmp(path, "name") == 0 &&
      node_is(node, "game") && node_is(parent_of(node), "response")) {
    std::string name((const char *)buf, strnlen((const char *)buf, size));
    std::lock_guard<std::mutex> lock(mx);
    player_name = name;
    chart_vf.clear(); // a new profile load is followed by its scores
    name_dirty = vf_dirty = true;
  } else if (r >= 104 && strcmp(path, "param") == 0 && node_is(node, "info")) {
    void *music = parent_of(node);
    void *game = parent_of(music);
    if (node_is(music, "music") && node_is(game, "game") &&
        node_is(parent_of(game), "response")) {
      // [0] mid [1] type [2] score [4] clear [5] grade [11] VF
      // [12] score [14] clear [15] grade of the previous version
      const uint32_t *v = (const uint32_t *)buf;
      if (v[0] > 0 && v[1] <= 5) {
        auto valid = [](uint32_t x, uint32_t max) {
          return x <= max ? (int)x : -1;
        };
        ChartRec rec;
        rec.server_vf = v[11];
        rec.score = v[2] > v[12] ? v[2] : v[12];
        rec.clear = std::max(valid(v[4], 6), valid(v[14], 6));
        rec.grade = std::max(valid(v[5], 10), valid(v[15], 10));
        std::lock_guard<std::mutex> lock(mx);
        chart_vf[(v[0] << 3) | v[1]] = rec;
        vf_dirty = true;
      }
    }
  }
  return r;
}

// Requests: each finished track in sv7_save_m (music_id, music_type, volforce)
static void *h_node_create(void *prop, void *parent, int type, const char *key,
                           uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
  void *res = o_node_create(prop, parent, type, key, a, b, c, d);
  if (key == nullptr || (key[0] != 'm' && key[0] != 'v'))
    return res;
  bool is_id = strcmp(key, "music_id") == 0;
  bool is_type = !is_id && strcmp(key, "music_type") == 0;
  bool is_vf = !is_id && !is_type && strcmp(key, "volforce") == 0;
  if ((is_id || is_type || is_vf) && node_is(parent, "track")) {
    std::lock_guard<std::mutex> lock(mx);
    if (is_id) {
      track_mid = (uint32_t)a;
      track_fields = 1;
    } else if (is_type) {
      track_type = (uint32_t)a;
      track_fields |= 2;
    } else {
      if (track_fields == 3 && track_type <= 5) {
        ChartRec &rec = chart_vf[(track_mid << 3) | track_type];
        if ((uint32_t)a > rec.played_vf) {
          rec.played_vf = (uint32_t)a;
          vf_dirty = true;
        }
        result_dirty = true;
      }
      track_fields = 0;
    }
  }
  return res;
}

static bool patch_iat(HMODULE mod, const char *dll, WORD ord, void *hook,
                      void **orig) {
  BYTE *base = (BYTE *)mod;
  PIMAGE_DOS_HEADER dos = (PIMAGE_DOS_HEADER)base;
  PIMAGE_NT_HEADERS nt = (PIMAGE_NT_HEADERS)(base + dos->e_lfanew);
  IMAGE_DATA_DIRECTORY dir =
      nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  if (dir.VirtualAddress == 0)
    return false;
  for (PIMAGE_IMPORT_DESCRIPTOR imp =
           (PIMAGE_IMPORT_DESCRIPTOR)(base + dir.VirtualAddress);
       imp->Name != 0; imp++) {
    if (_stricmp((const char *)(base + imp->Name), dll) != 0)
      continue;
    PIMAGE_THUNK_DATA oft = (PIMAGE_THUNK_DATA)(
        base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk
                                        : imp->FirstThunk));
    PIMAGE_THUNK_DATA ft = (PIMAGE_THUNK_DATA)(base + imp->FirstThunk);
    for (; oft->u1.AddressOfData != 0; oft++, ft++) {
      if (IMAGE_SNAP_BY_ORDINAL(oft->u1.Ordinal) &&
          IMAGE_ORDINAL(oft->u1.Ordinal) == ord) {
        DWORD old;
        if (!VirtualProtect(&ft->u1.Function, sizeof(void *), PAGE_READWRITE,
                            &old))
          return false;
        *orig = (void *)ft->u1.Function;
        ft->u1.Function = (ULONG_PTR)hook;
        VirtualProtect(&ft->u1.Function, sizeof(void *), old, &old);
        return true;
      }
    }
  }
  return false;
}

// Exports of AVS 2.17 are obfuscated as XCgsqzn<ordinal - 1 in hex>. Only
// hook when the ordinals really are that layout.
static bool avs_layout_ok(HMODULE avs) {
  const WORD ords[] = {ORD_FS_OPEN, ORD_NODE_CREATE, ORD_NODE_TRAVERSAL,
                       ORD_NODE_NAME, ORD_NODE_REFER};
  for (WORD o : ords) {
    char name[32];
    snprintf(name, sizeof(name), "XCgsqzn%07x", (unsigned)(o - 1));
    FARPROC by_ord = GetProcAddress(avs, MAKEINTRESOURCEA(o));
    if (by_ord == NULL || by_ord != GetProcAddress(avs, name))
      return false;
  }
  return true;
}

static void install() {
  HMODULE game = NULL;
  for (int i = 0; i < 1200 && game == NULL; i++) { // wait up to 2 min
    game = GetModuleHandleA("soundvoltex.dll");
    if (game == NULL)
      Sleep(100);
  }
  HMODULE avs = GetModuleHandleA("avs2-core.dll");
  if (game == NULL || avs == NULL || !avs_layout_ok(avs))
    return;
  p_trav = (node_trav_t)GetProcAddress(avs, MAKEINTRESOURCEA(ORD_NODE_TRAVERSAL));
  p_name = (node_name_t)GetProcAddress(avs, MAKEINTRESOURCEA(ORD_NODE_NAME));
  bool refer = patch_iat(game, "avs2-core.dll", ORD_NODE_REFER,
                         (void *)h_node_refer, (void **)&o_node_refer);
  bool create = patch_iat(game, "avs2-core.dll", ORD_NODE_CREATE,
                          (void *)h_node_create, (void **)&o_node_create);
  patch_iat(game, "avs2-core.dll", ORD_FS_OPEN, (void *)h_fs_open,
            (void **)&o_fs_open);
  active = refer && create;
}

static void reset_player() {
  std::lock_guard<std::mutex> lock(mx);
  player_name.clear();
  chart_vf.clear();
  track_fields = 0;
}
} // namespace hooks

static std::string level_text(int difnum) {
  if (difnum <= 0)
    return "";
  if (difnum % 10 != 0 || difnum >= 180)
    return std::to_string(difnum / 10) + "." + std::to_string(difnum % 10);
  return std::to_string(difnum / 10);
}

// "EXH 17", "GRV 18.5", "MXM 19.0"...
static std::string diff_label(int mid, int slot) {
  static const char *names[7] = {"", "NOV", "ADV", "EXH", "INF", "MXM", "ULT"};
  static const char *inf_names[8] = {"INF", "INF", "INF", "GRV",
                                     "HVN", "VVD", "XCD", "NBL"};
  if (slot < 1 || slot > 6)
    return "";
  std::string label = names[slot];
  int difnum = 0;
  {
    std::lock_guard<std::mutex> lock(song_map_mutex);
    auto it = song_map.find(mid);
    if (it != song_map.end()) {
      difnum = it->second.difnum[slot];
      if (slot == 4 && it->second.inf_ver >= 0 && it->second.inf_ver <= 7)
        label = inf_names[it->second.inf_ver];
    }
  }
  std::string lv = level_text(difnum);
  return lv.empty() ? label : label + " " + lv;
}

static std::string song_title(int mid) {
  std::lock_guard<std::mutex> lock(song_map_mutex);
  auto it = song_map.find(mid);
  return it != song_map.end() ? it->second.title : std::to_string(mid);
}

// Jacket for the chart: jk_<id>_<slot>.png, falling back to lower slots.
static std::string chart_jacket(const std::string &folder, int mid, int slot) {
  char file[64];
  for (int s = slot; s >= 1; s--) {
    snprintf(file, sizeof(file), "jk_%04d_%d.png", mid, s);
    std::string rel = folder + "/" + file;
    if (GetFileAttributesA((game_dir() + "data/music/" + rel).c_str()) !=
        INVALID_FILE_ATTRIBUTES)
      return rel;
  }
  snprintf(file, sizeof(file), "jk_%04d_1.png", mid);
  return folder + "/" + file;
}

// Per-chart VF exactly as soundvoltex.dll computes it (FUN_1806170a0 in the
// KFC-2026121600 build): level*10 * score * 2 / 1000 * grade% * clear% / 1e6.
// Returns -1 when we don't know the chart's level.
static long long game_force(int mid, int type, uint32_t score, int clear,
                            int grade) {
  static const uint32_t grade_coef[11] = {80, 80, 82, 85, 88, 91,
                                          94, 97, 100, 102, 105};
  static const uint32_t clear_coef[7] = {50, 50, 100, 102, 104, 106, 110};
  if (mid == 1259 || mid == 1438) // excluded by the game
    return 0;
  int level = 0;
  {
    std::lock_guard<std::mutex> lock(song_map_mutex);
    auto it = song_map.find(mid);
    if (it == song_map.end() || type < 0 || type > 5)
      return -1;
    level = it->second.difnum[type + 1];
  }
  if (grade < 0 || grade > 10)
    grade = 0;
  if (clear < 0 || clear > 6)
    clear = 0;
  uint64_t q = (uint64_t)level * score * 2 / 1000;
  uint64_t g = (uint32_t)(q * grade_coef[grade]) / 100;
  return (long long)(g * clear_coef[clear] / 1000000);
}

// VF of one chart as the game shows it.
static uint32_t chart_force(uint32_t key, const hooks::ChartRec &rec) {
  uint32_t vf;
  long long computed =
      game_force((int)(key >> 3), (int)(key & 7), rec.score, rec.clear, rec.grade);
  if (computed >= 0)
    vf = rec.server_vf < (uint64_t)computed ? rec.server_vf : (uint32_t)computed;
  else // unknown level: trust the server only if it looks like a VF
    vf = rec.server_vf <= 600 ? rec.server_vf : 0;
  return rec.played_vf > vf ? rec.played_vf : vf;
}

// Applies what the hooks saw (called from the updater thread).
static void process_hook_events() {
  bool name_d, vf_d, chart_d, result_d;
  std::string name, folder;
  std::vector<std::pair<uint32_t, hooks::ChartRec>> charts;
  std::vector<uint32_t> vfs;
  int mid, slot;
  {
    std::lock_guard<std::mutex> lock(hooks::mx);
    name_d = hooks::name_dirty;
    vf_d = hooks::vf_dirty;
    chart_d = hooks::chart_dirty;
    result_d = hooks::result_dirty;
    hooks::name_dirty = hooks::vf_dirty = hooks::chart_dirty =
        hooks::result_dirty = false;
    name = hooks::player_name;
    mid = hooks::chart_mid;
    slot = hooks::chart_slot;
    folder = hooks::chart_folder;
    if (vf_d)
      charts.assign(hooks::chart_vf.begin(), hooks::chart_vf.end());
  }
  if (!name_d && !vf_d && !chart_d && !result_d)
    return;

  std::lock_guard<std::recursive_mutex> state(state_mx);
  if (name_d) {
    hook_player_name = trim_str(sjis_to_utf8(name));
    if (!hook_player_name.empty())
      in_session = true; // profile loaded: a player is in (even w/o the log)
  }
  if (vf_d) {
    for (const auto &c : charts)
      vfs.push_back(chart_force(c.first, c.second));
    // VolForce = sum of the 50 best per-chart values, shown as x.xxx
    size_t top = vfs.size() < 50 ? vfs.size() : 50;
    std::partial_sort(vfs.begin(), vfs.begin() + top, vfs.end(),
                      std::greater<uint32_t>());
    unsigned long long sum = 0;
    for (size_t i = 0; i < top; i++)
      sum += vfs[i];
    if (sum > 0) {
      char buf[32];
      snprintf(buf, sizeof(buf), "%.3f", (double)sum / 1000.0);
      hook_volforce_text = buf;
    } else {
      hook_volforce_text.clear();
    }
  }
  // Megamix Battle preloads several charts at once: no single song to show.
  if (chart_d && mid > 0 && current_scene != "MEGAMIXBATTLE_SCENE") {
    chart_lock_mid = mid;
    current_diff_slot = slot;
    current_diff_label = diff_label(mid, slot);
    current_song_id = std::to_string(mid);
    current_song = song_title(mid);
    current_jacket_path = chart_jacket(folder, mid, slot);
    if (!in_session || current_scene == "DEMO_GAME") {
      current_state = "Demo"; // attract mode demo play
    } else if (current_state != "Playing") {
      current_state = "Playing";
      start_time = get_time_sec();
    }
  }
  if (result_d && current_state == "Playing")
    current_state = "Results";
  update_presence();
}

static void update_dynamic_player_name() {
  if (hooks::active)
    return; // the hooks already give us the real profile name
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

// Fetch name + VolForce from the RyuNET Rich Presence endpoint. Fallback only:
// when the game hooks are active they already give both, for any server.
static void poll_ryunet() {
  if (hooks::active || g_config.card_id.empty())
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
  if (changed) {
    std::lock_guard<std::recursive_mutex> state(state_mx);
    update_presence();
  }
}

void rpc_updater_thread() {
  while (true) {
    TargetRPC target;
    bool changed = false;

    process_hook_events();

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

  if (current_state == "Playing" || current_state == "Results" ||
      current_state == "Demo") {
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
  // Data read from the game's own traffic wins: it is what the game shows.
  if (!hook_player_name.empty())
    display_name = hook_player_name;
  if (!hook_volforce_text.empty())
    vf_text = hook_volforce_text;

  // Song with the chart being played, e.g. "Title [EXH 17]"
  std::string song_text = current_song;
  if (current_diff_slot > 0 && !current_diff_label.empty() &&
      current_song != "..." && current_song != "Browsing...")
    song_text += " [" + current_diff_label + "]";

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

    next.state = "Playing: " + song_text;
    if (current_song == "Browsing..." || current_song == "...")
      next.state = "Loading...";
    next.large_text = get_safe_string(song_text);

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

    next.state = "Result: " + song_text;
    next.large_text = get_safe_string(song_text);

    if (play_mode == "Megamix Battle") {
      next.details = "Megamix Battle";
      next.state = "Result";
      next.large_text = "Megamix Battle";
    }
    next.small_image = "";
    next.small_text = "";
  } else if (current_state == "Demo") {
    // Attract mode: the cabinet plays a song by itself, nobody is playing.
    next.details = "Demo Play";
    next.state = "Demo: " + song_text;
    if (current_song == "Browsing..." || current_song == "...")
      next.state = "Demo";
    next.large_text = get_safe_string(song_text);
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
    // Nobody logged in yet (title loop, boot, login...): no player to show.
    next.large_text = (hooks::active && hook_player_name.empty())
                          ? "SOUND VOLTEX"
                          : name_with_vf;
    next.small_image = "";
    next.small_text = "";
  }

  // Discord rejects the whole activity when a text field is over 128 chars.
  next.state = clip_text(next.state);
  next.details = clip_text(next.details);
  next.large_text = clip_text(next.large_text);
  next.small_text = clip_text(next.small_text);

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

    // Level per chart: <difficulty><novice>...<difnum>130</difnum>...
    static const char *diff_tags[7] = {"",         "novice",  "advanced",
                                       "exhaust",  "infinite", "maximum",
                                       "ultimate"};
    size_t diff_pos = block.find("<difficulty>");
    for (int s = 1; s <= 6 && diff_pos != std::string::npos; s++) {
      size_t p = block.find(std::string("<") + diff_tags[s] + ">", diff_pos);
      if (p == std::string::npos)
        continue;
      size_t close = block.find(std::string("</") + diff_tags[s] + ">", p);
      size_t dn = block.find("<difnum", p);
      if (dn == std::string::npos || (close != std::string::npos && dn > close))
        continue;
      size_t gt = block.find('>', dn);
      if (gt != std::string::npos)
        sd.difnum[s] = atoi(block.c_str() + gt + 1);
    }
    size_t iv = block.find("<inf_ver");
    if (iv != std::string::npos) {
      size_t gt = block.find('>', iv);
      if (gt != std::string::npos)
        sd.inf_ver = atoi(block.c_str() + gt + 1);
    }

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

static void clear_chart() {
  chart_lock_mid = -1;
  current_diff_slot = 0;
  current_diff_label.clear();
}

// The player left (card out / game over / back to the title loop).
static void leave_player_session() {
  in_session = false;
  play_mode = "";
  active_event = "";
  current_song = "...";
  current_song_id = "";
  current_jacket_path = "";
  clear_chart();
  hook_player_name.clear();
  hook_volforce_text.clear();
  hooks::reset_player();
  start_time = get_time_sec();
}

static bool starts_with(const std::string &s, const char *prefix) {
  return s.compare(0, strlen(prefix), prefix) == 0;
}

// Maps the game's scene names (SDVX ∇, soundvoltex.dll) to presence states.
static void handle_scene(const std::string &scene) {
  if (scene.empty())
    return;
  current_scene = scene;
  // Leaving an attract-mode demo: its song has nothing to do with the player.
  if (current_state == "Demo" && scene != "DEMO_GAME") {
    current_song = "...";
    current_song_id = "";
    current_jacket_path = "";
    clear_chart();
  }
  std::string state = current_state, sub = sub_menu, old_mode = play_mode;

  if (scene == "MUSICSELECT") {
    in_session = true;
    if (current_state != "Selecting") {
      state = "Selecting";
      clear_chart();
      if (current_song == "..." && active_event != "Hexa Diver")
        current_song = "Browsing...";
    }
  } else if (scene == "ALTERNATIVE_GAME_SCENE" ||
             scene == "BATTLE_GAME_SCENE" ||
             scene == "AUTOMATION_GAME_SCENE" || scene == "ARENA_GAME_SCENE") {
    in_session = true;
    if (current_state != "Playing") {
      state = "Playing";
      start_time = get_time_sec();
    }
  } else if (scene == "MEGAMIXBATTLE_SCENE" || scene == "MEGAMIX_GAME_SCENE" ||
             starts_with(scene, "MEGAMIX_BATTLE")) {
    in_session = true;
    play_mode = "Megamix Battle";
    state = "Playing";
  } else if (scene == "RESULT_SCENE") {
    state = "Results";
  } else if (scene == "T_RESULT_SCENE") {
    state = "TotalResults";
    sub = "";
  } else if (scene == "MYROOM_SCENE") {
    in_session = true;
    state = "Menu";
    sub = "My Room";
  } else if (scene == "ARENA_MATCHMAKE_SCENE") {
    in_session = true;
    if (play_mode.empty())
      play_mode = "Arena Battle";
    state = "Menu";
    sub = "Matchmaking...";
  } else if (scene == "CARD_ENTRY_MODE_SELECT_SCENE") {
    in_session = true;
    state = "Menu";
    sub = "Choosing Mode";
  } else if (scene == "NAME_ENTRY_SCENE" || scene == "CARD_ENTRY_REGIST_SCENE" ||
             scene == "CARD_ENTRY_NEWEAPASS_SCENE") {
    in_session = true;
    state = "Menu";
    sub = "Registering";
  } else if (starts_with(scene, "CARD_ENTRY") &&
             scene != "CARD_ENTRY_END_SCENE" &&
             scene != "CARD_ENTRY_ERROREND_SCENE") {
    in_session = true;
    state = "Menu";
    sub = "Logging In...";
  } else if (scene == "DEMO_GAME") {
    clear_chart();
    state = "Demo";
  } else if (scene == "DEMO_TUTORIAL" || scene == "TUTORIAL") {
    state = "Menu";
    sub = "Tutorial";
  } else if (scene == "CARD_OUT_SCENE" || scene == "GAMEOVER") {
    if (in_session)
      leave_player_session();
    state = "Menu";
    sub = "Game Over";
  } else if (scene == "TITLEDEMO_FLOW" || scene == "TITLE_SCENE" ||
             scene == "WARNING_SCENE" || scene == "ATTRACT_DEMO_VIDEO_SCENE") {
    if (in_session)
      leave_player_session();
    state = "Menu";
    sub = "Title Screen";
  } else if (scene == "APPMAINFLOW" || scene == "BOOT" ||
             scene == "NETWORK_CONFIRM" || scene == "ONLINEUPDATE" ||
             scene == "CONFIG_VERISON_CHECK") {
    state = "Menu";
    sub = "Starting Up...";
  } else if (scene == "TESTMODE_FLOW" ||
             scene.find("_TEST_MENU") != std::string::npos) {
    state = "Menu";
    sub = "Test Menu";
  } else {
    return; // transitions (CAUTION, NETWORK_ERROR_CHECK_SCENE, ...)
  }

  if (state != current_state || sub != sub_menu || play_mode != old_mode) {
    current_state = state;
    sub_menu = sub;
    update_presence();
  }
}

static void parse_line_impl(const std::string &line);
static void parse_line(const std::string &line) {
  std::lock_guard<std::recursive_mutex> state(state_mx);
  parse_line_impl(line);
}

static void parse_line_impl(const std::string &line) {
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
      // Once the hooks saw the chart file, they own song + jacket until the
      // player is back in the song select.
      if (chart_lock_mid > 0 &&
          (current_state == "Playing" || current_state == "Results" ||
           current_state == "Demo"))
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

  // 4. Screens: the game logs "I:Attach: in <SCENE>" when it switches scene.
  static const std::string ATTACH = "Attach: in ";
  size_t attach_pos = line.find(ATTACH);
  if (attach_pos != std::string::npos)
    handle_scene(trim_str(line.substr(attach_pos + ATTACH.size())));

  if (in_session && current_state == "Menu" &&
      line.find("in ") != std::string::npos) {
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

  std::thread(hooks::install).detach();
  std::thread(load_song_map_thread).detach();
  std::thread(rpc_updater_thread).detach();

  poll_ryunet();

  {
    std::lock_guard<std::recursive_mutex> state(state_mx);
    start_time = get_time_sec();
    session_start_time = start_time;
    update_presence();
  }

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
