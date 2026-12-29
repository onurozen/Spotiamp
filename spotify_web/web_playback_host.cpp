#include "stdafx.h"
#include "web_playback_host.h"
#include "json_min.h"

#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <string.h>
#include <string>

extern "C" void SpotiampLog(const char *fmt, ...);

static volatile bool g_running = false;
static HANDLE g_thread = NULL;
static SOCKET g_listen = INVALID_SOCKET;
static SpotifyTokenProviderFn g_token_fn = NULL;
static void *g_token_ctx = NULL;
static bool g_browser_launched = false;

static const char *kPlayerHtml =
    "<!DOCTYPE html><html><head><meta charset='utf-8'>"
    "<title>Spotiamp Audio Engine</title>"
    "<style>"
    "body{background:#181818;color:#d0d0d0;font-family:sans-serif;font-size:13px;padding:12px;margin:0}"
    ".ok{color:#1db954}.err{color:#e55353}"
    "</style></head><body>"
    "<b>Spotiamp Audio Engine</b>"
    "<div id='status'>Initializing Spotify Web Playback SDK...</div>"
    "<script src='https://sdk.scdn.co/spotify-player.js'></script>"
    "<script>"
    "function setStatus(msg,cls){var el=document.getElementById('status');el.textContent=msg;el.className=cls||'';}"
    "window.onSpotifyWebPlaybackSDKReady=function(){"
    "  var player=new Spotify.Player({"
    "    name:'Spotiamp',"
    "    getOAuthToken:function(cb){"
    "      fetch('/token').then(function(r){return r.json();}).then(function(d){"
    "        if(d&&d.access_token){cb(d.access_token);}else{setStatus('Waiting for login...','err');}"
    "      }).catch(function(e){setStatus('Token error: '+e,'err');});"
    "    },"
    "    volume:0.8"
    "  });"
    "  player.addListener('ready',function(d){setStatus('Connected as Spotiamp ('+d.device_id+')','ok');});"
    "  player.addListener('not_ready',function(){setStatus('Device offline','err');});"
    "  player.addListener('initialization_error',function(e){setStatus('Init error: '+e.message,'err');});"
    "  player.addListener('authentication_error',function(e){setStatus('Auth error (log out & back in to grant streaming scope): '+e.message,'err');});"
    "  player.addListener('account_error',function(e){setStatus('Account error (Spotify Premium required): '+e.message,'err');});"
    "  player.addListener('playback_error',function(e){setStatus('Playback error: '+e.message,'err');});"
    "  player.connect();"
    "};"
    "</script></body></html>";

static void SendHttpResponse(SOCKET sock, const char *status, const char *content_type, const std::string &body) {
  char hdr[512];
  int hlen = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 %s\r\n"
                      "Content-Type: %s\r\n"
                      "Content-Length: %d\r\n"
                      "Cache-Control: no-store\r\n"
                      "Connection: close\r\n\r\n",
                      status, content_type, (int)body.size());
  send(sock, hdr, hlen, 0);
  if (!body.empty()) send(sock, body.data(), (int)body.size(), 0);
}

static DWORD WINAPI ServerProc(PVOID arg) {
  while (g_running) {
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(g_listen, &fds);
    timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 500000;
    if (select(0, &fds, NULL, NULL, &tv) <= 0) continue;

    SOCKET client = accept(g_listen, NULL, NULL);
    if (client == INVALID_SOCKET) continue;

    char req[2048];
    int n = recv(client, req, sizeof(req) - 1, 0);
    if (n > 0) {
      req[n] = '\0';
      std::string s(req, n);
      if (s.compare(0, 11, "GET /player") == 0 || s.compare(0, 6, "GET / ") == 0) {
        SendHttpResponse(client, "200 OK", "text/html; charset=utf-8", kPlayerHtml);
      } else if (s.compare(0, 10, "GET /token") == 0) {
        std::string tok = g_token_fn ? g_token_fn(g_token_ctx) : "";
        std::string json = "{\"access_token\":\"" + json_min::Escape(tok) + "\"}";
        SendHttpResponse(client, "200 OK", "application/json", json);
      } else {
        SendHttpResponse(client, "404 Not Found", "text/plain", "Not Found");
      }
    }
    closesocket(client);
  }
  return 0;
}

bool WebPlaybackHostStart(SpotifyTokenProviderFn token_fn, void *ctx) {
  if (g_running) return true;
  g_token_fn = token_fn;
  g_token_ctx = ctx;

  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);

  g_listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (g_listen == INVALID_SOCKET) return false;

  int reuse = 1;
  setsockopt(g_listen, SOL_SOCKET, SO_REUSEADDR, (const char *)&reuse, sizeof(reuse));

  sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(SPOTIAMP_PLAYER_PORT);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

  if (bind(g_listen, (sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR ||
      listen(g_listen, 4) == SOCKET_ERROR) {
    SpotiampLog("[player] Failed to bind Web Playback host on 127.0.0.1:%d", SPOTIAMP_PLAYER_PORT);
    closesocket(g_listen);
    g_listen = INVALID_SOCKET;
    return false;
  }

  g_running = true;
  DWORD tid = 0;
  g_thread = CreateThread(NULL, 0, ServerProc, NULL, 0, &tid);
  SpotiampLog("[player] Web Playback SDK host listening on http://127.0.0.1:%d/player", SPOTIAMP_PLAYER_PORT);
  return true;
}

void WebPlaybackHostStop() {
  if (!g_running) return;
  g_running = false;
  if (g_listen != INVALID_SOCKET) {
    closesocket(g_listen);
    g_listen = INVALID_SOCKET;
  }
  if (g_thread) {
    WaitForSingleObject(g_thread, 2000);
    CloseHandle(g_thread);
    g_thread = NULL;
  }
}

void WebPlaybackHostLaunchBrowser() {
  if (g_browser_launched) return;
  g_browser_launched = true;
  char url[128];
  snprintf(url, sizeof(url), "http://127.0.0.1:%d/player", SPOTIAMP_PLAYER_PORT);
  char args[256];
  snprintf(args, sizeof(args), "--app=%s --window-size=420,160", url);
  // Prefer Edge app-mode (preinstalled on Windows 10/11); fall back to default browser.
  HINSTANCE res = ShellExecuteA(NULL, "open", "msedge.exe", args, NULL, SW_SHOWMINNOACTIVE);
  if ((INT_PTR)res <= 32) {
    res = ShellExecuteA(NULL, "open", "chrome.exe", args, NULL, SW_SHOWMINNOACTIVE);
  }
  if ((INT_PTR)res <= 32) {
    ShellExecuteA(NULL, "open", url, NULL, NULL, SW_SHOWNORMAL);
  }
  SpotiampLog("[player] Launched Web Playback SDK host in browser (%s)", url);
}
