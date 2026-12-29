#include "stdafx.h"
#include "spotify_auth.h"
#include "json_min.h"

#include <winsock2.h>
#include <windows.h>
#include <wininet.h>
#include <wincrypt.h>
#include <shellapi.h>
#include <stdio.h>
#include <string.h>
#include <vector>

extern "C" void SpotiampLog(const char *fmt, ...);

static const char *kSpotifyScopes =
    "streaming "
    "user-read-private "
    "user-read-email "
    "playlist-read-private "
    "playlist-read-collaborative "
    "playlist-modify-public "
    "playlist-modify-private "
    "user-library-read "
    "user-read-playback-state "
    "user-modify-playback-state "
    "user-read-currently-playing";

static std::string Base64Encode(const unsigned char *data, size_t len, bool url_safe) {
  static const char kStd[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  static const char kUrl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  const char *tbl = url_safe ? kUrl : kStd;
  std::string out;
  out.reserve(((len + 2) / 3) * 4);
  for (size_t i = 0; i < len; i += 3) {
    unsigned int v = (unsigned int)data[i] << 16;
    if (i + 1 < len) v |= (unsigned int)data[i + 1] << 8;
    if (i + 2 < len) v |= (unsigned int)data[i + 2];
    out.push_back(tbl[(v >> 18) & 0x3F]);
    out.push_back(tbl[(v >> 12) & 0x3F]);
    if (i + 1 < len) out.push_back(tbl[(v >> 6) & 0x3F]);
    else if (!url_safe) out.push_back('=');
    if (i + 2 < len) out.push_back(tbl[v & 0x3F]);
    else if (!url_safe) out.push_back('=');
  }
  return out;
}

static int Base64Val(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+' || c == '-') return 62;
  if (c == '/' || c == '_') return 63;
  return -1;
}

static std::vector<unsigned char> Base64Decode(const std::string &s) {
  std::vector<unsigned char> out;
  int val = 0, valb = -8;
  for (size_t i = 0; i < s.size(); ++i) {
    int d = Base64Val(s[i]);
    if (d < 0) continue;
    val = (val << 6) + d;
    valb += 6;
    if (valb >= 0) {
      out.push_back((unsigned char)((val >> valb) & 0xFF));
      valb -= 8;
    }
  }
  return out;
}

static bool RandomBytes(unsigned char *buf, size_t len) {
  HCRYPTPROV prov = 0;
  if (!CryptAcquireContextW(&prov, NULL, NULL, PROV_RSA_AES, CRYPT_VERIFYCONTEXT | CRYPT_SILENT)) {
    if (!CryptAcquireContextW(&prov, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT | CRYPT_SILENT))
      return false;
  }
  BOOL ok = CryptGenRandom(prov, (DWORD)len, buf);
  CryptReleaseContext(prov, 0);
  return ok != FALSE;
}

static bool Sha256(const void *data, size_t len, unsigned char out[32]) {
  HCRYPTPROV prov = 0;
  if (!CryptAcquireContextW(&prov, NULL, NULL, PROV_RSA_AES, CRYPT_VERIFYCONTEXT | CRYPT_SILENT))
    return false;
  HCRYPTHASH hash = 0;
  bool ok = false;
  if (CryptCreateHash(prov, CALG_SHA_256, 0, 0, &hash)) {
    if (CryptHashData(hash, (const BYTE *)data, (DWORD)len, 0)) {
      DWORD hlen = 32;
      if (CryptGetHashParam(hash, HP_HASHVAL, out, &hlen, 0) && hlen == 32)
        ok = true;
    }
    CryptDestroyHash(hash);
  }
  CryptReleaseContext(prov, 0);
  return ok;
}

std::string SpotifyUrlEncode(const std::string &s) {
  static const char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(s.size() * 3);
  for (size_t i = 0; i < s.size(); ++i) {
    unsigned char c = (unsigned char)s[i];
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
      out.push_back((char)c);
    } else {
      out.push_back('%');
      out.push_back(kHex[(c >> 4) & 0xF]);
      out.push_back(kHex[c & 0xF]);
    }
  }
  return out;
}

static std::string UrlDecode(const std::string &s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size()) {
      int hi = json_min::HexDigit(s[i + 1]);
      int lo = json_min::HexDigit(s[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back((char)((hi << 4) | lo));
        i += 2;
        continue;
      }
    } else if (s[i] == '+') {
      out.push_back(' ');
      continue;
    }
    out.push_back(s[i]);
  }
  return out;
}

std::string SpotifyProtectToken(const std::string &plaintext) {
  if (plaintext.empty()) return "";
  DATA_BLOB in_blob, out_blob;
  in_blob.pbData = (BYTE *)plaintext.data();
  in_blob.cbData = (DWORD)plaintext.size();
  if (!CryptProtectData(&in_blob, L"SpotiampToken", NULL, NULL, NULL, 0, &out_blob))
    return "";
  std::string encoded = "dpapi:" + Base64Encode(out_blob.pbData, out_blob.cbData, false);
  LocalFree(out_blob.pbData);
  return encoded;
}

std::string SpotifyUnprotectToken(const std::string &encoded) {
  if (encoded.size() < 6 || encoded.compare(0, 6, "dpapi:") != 0)
    return "";
  std::vector<unsigned char> raw = Base64Decode(encoded.substr(6));
  if (raw.empty()) return "";
  DATA_BLOB in_blob, out_blob;
  in_blob.pbData = raw.data();
  in_blob.cbData = (DWORD)raw.size();
  if (!CryptUnprotectData(&in_blob, NULL, NULL, NULL, NULL, 0, &out_blob))
    return "";
  std::string result((const char *)out_blob.pbData, out_blob.cbData);
  LocalFree(out_blob.pbData);
  return result;
}

SpotifyHttpResponse SpotifyHttpRequest(const char *method,
                                       const char *host,
                                       const char *path,
                                       const char *headers,
                                       const std::string &body) {
  SpotifyHttpResponse resp;
  HINTERNET hInet = InternetOpenA("Spotiamp/2.0", INTERNET_OPEN_TYPE_PRECONFIG, NULL, NULL, 0);
  if (!hInet) return resp;

  DWORD timeout = 15000;
  InternetSetOptionA(hInet, INTERNET_OPTION_CONNECT_TIMEOUT, &timeout, sizeof(timeout));
  InternetSetOptionA(hInet, INTERNET_OPTION_SEND_TIMEOUT, &timeout, sizeof(timeout));
  InternetSetOptionA(hInet, INTERNET_OPTION_RECEIVE_TIMEOUT, &timeout, sizeof(timeout));

  HINTERNET hConn = InternetConnectA(hInet, host, INTERNET_DEFAULT_HTTPS_PORT, NULL, NULL, INTERNET_SERVICE_HTTP, 0, 0);
  if (!hConn) {
    InternetCloseHandle(hInet);
    return resp;
  }

  DWORD flags = INTERNET_FLAG_SECURE | INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_NO_COOKIES;
  HINTERNET hReq = HttpOpenRequestA(hConn, method, path, NULL, NULL, NULL, flags, 0);
  if (!hReq) {
    InternetCloseHandle(hConn);
    InternetCloseHandle(hInet);
    return resp;
  }

  DWORD hdr_len = headers ? (DWORD)strlen(headers) : 0;
  LPVOID body_ptr = body.empty() ? NULL : (LPVOID)body.data();
  DWORD body_len = (DWORD)body.size();
  if (HttpSendRequestA(hReq, headers, hdr_len, body_ptr, body_len)) {
    DWORD status = 0, status_sz = sizeof(status);
    HttpQueryInfoA(hReq, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &status, &status_sz, NULL);
    resp.status_code = (int)status;

    char buf[4096];
    DWORD read = 0;
    while (InternetReadFile(hReq, buf, sizeof(buf), &read) && read > 0) {
      resp.body.append(buf, read);
      read = 0;
    }
  } else {
    SpotiampLog("[http] %s https://%s%s failed (err=%lu)", method, host, path, GetLastError());
  }

  InternetCloseHandle(hReq);
  InternetCloseHandle(hConn);
  InternetCloseHandle(hInet);
  return resp;
}

static std::string ExtractQueryParam(const std::string &query, const char *name) {
  std::string key = std::string(name) + "=";
  size_t pos = 0;
  while (pos < query.size()) {
    if (query.compare(pos, key.size(), key) == 0) {
      size_t start = pos + key.size();
      size_t amp = query.find('&', start);
      return UrlDecode(amp == std::string::npos ? query.substr(start) : query.substr(start, amp - start));
    }
    size_t amp = query.find('&', pos);
    if (amp == std::string::npos) break;
    pos = amp + 1;
  }
  return "";
}

static void SendHttpText(SOCKET sock, const char *status, const char *html) {
  char hdr[512];
  int hlen = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 %s\r\n"
                      "Content-Type: text/html; charset=utf-8\r\n"
                      "Content-Length: %d\r\n"
                      "Connection: close\r\n\r\n",
                      status, (int)strlen(html));
  send(sock, hdr, hlen, 0);
  send(sock, html, (int)strlen(html), 0);
}

bool SpotifyOAuthPKCEFlow(const std::string &client_id,
                          int port,
                          std::string &out_access_token,
                          std::string &out_refresh_token,
                          int &out_expires_in,
                          std::string &out_error) {
  if (client_id.empty()) {
    out_error = "Missing Spotify Client ID.";
    return false;
  }

  unsigned char verifier_raw[32];
  unsigned char state_raw[16];
  if (!RandomBytes(verifier_raw, sizeof(verifier_raw)) ||
      !RandomBytes(state_raw, sizeof(state_raw))) {
    out_error = "Failed to generate PKCE random bytes.";
    return false;
  }

  std::string verifier = Base64Encode(verifier_raw, sizeof(verifier_raw), true);
  std::string state = Base64Encode(state_raw, sizeof(state_raw), true);
  unsigned char digest[32];
  if (!Sha256(verifier.data(), verifier.size(), digest)) {
    out_error = "Failed to compute SHA-256 code challenge.";
    return false;
  }
  std::string challenge = Base64Encode(digest, sizeof(digest), true);

  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);

  SOCKET listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (listen_sock == INVALID_SOCKET) {
    out_error = "Failed to create loopback socket.";
    return false;
  }

  int reuse = 1;
  setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, (const char *)&reuse, sizeof(reuse));

  sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons((unsigned short)port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

  if (bind(listen_sock, (sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR ||
      listen(listen_sock, 4) == SOCKET_ERROR) {
    closesocket(listen_sock);
    out_error = "Failed to bind loopback callback server on 127.0.0.1.";
    return false;
  }

  char redirect_uri[128];
  snprintf(redirect_uri, sizeof(redirect_uri), "http://127.0.0.1:%d/callback", port);

  std::string auth_url = "https://accounts.spotify.com/authorize"
                         "?client_id=" + SpotifyUrlEncode(client_id) +
                         "&response_type=code"
                         "&redirect_uri=" + SpotifyUrlEncode(redirect_uri) +
                         "&code_challenge_method=S256"
                         "&code_challenge=" + SpotifyUrlEncode(challenge) +
                         "&state=" + SpotifyUrlEncode(state) +
                         "&scope=" + SpotifyUrlEncode(kSpotifyScopes);

  SpotiampLog("[oauth] Opening browser for PKCE login (redirect_uri=%s)", redirect_uri);
  ShellExecuteA(NULL, "open", auth_url.c_str(), NULL, NULL, SW_SHOWNORMAL);

  std::string code;
  DWORD deadline = GetTickCount() + 180000;
  bool got_callback = false;
  while ((LONG)(deadline - GetTickCount()) > 0 && !got_callback) {
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(listen_sock, &fds);
    timeval tv;
    tv.tv_sec = 1;
    tv.tv_usec = 0;
    if (select(0, &fds, NULL, NULL, &tv) <= 0)
      continue;

    SOCKET client = accept(listen_sock, NULL, NULL);
    if (client == INVALID_SOCKET) continue;

    char req[4096];
    int n = recv(client, req, sizeof(req) - 1, 0);
    if (n <= 0) {
      closesocket(client);
      continue;
    }
    req[n] = '\0';

    std::string req_str(req, n);
    if (req_str.compare(0, 4, "GET ") != 0) {
      SendHttpText(client, "400 Bad Request", "<html><body>Bad Request</body></html>");
      closesocket(client);
      continue;
    }
    size_t sp = req_str.find(' ', 4);
    std::string target = (sp == std::string::npos) ? "" : req_str.substr(4, sp - 4);
    if (target.compare(0, 9, "/callback") != 0) {
      SendHttpText(client, "404 Not Found", "<html><body>Not Found</body></html>");
      closesocket(client);
      continue;
    }

    size_t qpos = target.find('?');
    std::string query = (qpos == std::string::npos) ? "" : target.substr(qpos + 1);
    std::string got_state = ExtractQueryParam(query, "state");
    std::string got_err = ExtractQueryParam(query, "error");
    code = ExtractQueryParam(query, "code");

    if (!got_err.empty()) {
      out_error = "Spotify authorization error: " + got_err;
      SendHttpText(client, "200 OK", "<html><body style='font-family:sans-serif;text-align:center;margin-top:60px'><h2>Spotiamp Login Failed</h2><p>You can close this window and check Spotiamp.</p></body></html>");
      closesocket(client);
      break;
    }
    if (got_state != state || code.empty()) {
      out_error = "Invalid OAuth state or missing authorization code.";
      SendHttpText(client, "400 Bad Request", "<html><body style='font-family:sans-serif;text-align:center;margin-top:60px'><h2>Invalid Callback</h2><p>State mismatch or missing code.</p></body></html>");
      closesocket(client);
      break;
    }

    SendHttpText(client, "200 OK", "<html><body style='font-family:sans-serif;text-align:center;margin-top:60px'><h2>Spotiamp Connected!</h2><p>You can close this tab and return to Spotiamp.</p></body></html>");
    closesocket(client);
    got_callback = true;
  }

  closesocket(listen_sock);
  if (!got_callback) {
    if (out_error.empty()) out_error = "Timed out waiting for browser callback.";
    return false;
  }

  std::string form = "client_id=" + SpotifyUrlEncode(client_id) +
                     "&grant_type=authorization_code"
                     "&code=" + SpotifyUrlEncode(code) +
                     "&redirect_uri=" + SpotifyUrlEncode(redirect_uri) +
                     "&code_verifier=" + SpotifyUrlEncode(verifier);

  SpotifyHttpResponse resp = SpotifyHttpRequest(
      "POST", "accounts.spotify.com", "/api/token",
      "Content-Type: application/x-www-form-urlencoded\r\n", form);

  if (resp.status_code != 200) {
    SpotiampLog("[oauth] Token exchange failed: HTTP %d %s", resp.status_code, resp.body.c_str());
    out_error = "Token exchange failed (HTTP " + std::to_string(resp.status_code) + ").";
    return false;
  }

  JsonVal root;
  if (!json_min::Parse(resp.body, root)) {
    out_error = "Failed to parse token response JSON.";
    return false;
  }

  out_access_token = root.get_str("access_token");
  out_refresh_token = root.get_str("refresh_token");
  out_expires_in = root.get_int("expires_in", 3600);
  if (out_access_token.empty()) {
    out_error = "Spotify did not return an access_token.";
    return false;
  }
  SpotiampLog("[oauth] PKCE login succeeded (expires_in=%d)", out_expires_in);
  return true;
}

bool SpotifyRefreshAccessToken(const std::string &client_id,
                               const std::string &refresh_token,
                               std::string &out_access_token,
                               std::string &out_new_refresh_token,
                               int &out_expires_in,
                               std::string &out_error) {
  if (client_id.empty() || refresh_token.empty()) {
    out_error = "Missing client_id or refresh_token.";
    return false;
  }

  std::string form = "client_id=" + SpotifyUrlEncode(client_id) +
                     "&grant_type=refresh_token"
                     "&refresh_token=" + SpotifyUrlEncode(refresh_token);

  SpotifyHttpResponse resp = SpotifyHttpRequest(
      "POST", "accounts.spotify.com", "/api/token",
      "Content-Type: application/x-www-form-urlencoded\r\n", form);

  if (resp.status_code != 200) {
    SpotiampLog("[oauth] Token refresh failed: HTTP %d %s", resp.status_code, resp.body.c_str());
    out_error = "Token refresh failed (HTTP " + std::to_string(resp.status_code) + ").";
    return false;
  }

  JsonVal root;
  if (!json_min::Parse(resp.body, root)) {
    out_error = "Failed to parse refresh response JSON.";
    return false;
  }

  out_access_token = root.get_str("access_token");
  out_new_refresh_token = root.get_str("refresh_token", refresh_token.c_str());
  out_expires_in = root.get_int("expires_in", 3600);
  if (out_access_token.empty()) {
    out_error = "Refresh response missing access_token.";
    return false;
  }
  SpotiampLog("[oauth] Access token refreshed (expires_in=%d)", out_expires_in);
  return true;
}
