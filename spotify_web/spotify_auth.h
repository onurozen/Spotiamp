#ifndef SPOTIAMP_SPOTIFY_AUTH_H_
#define SPOTIAMP_SPOTIFY_AUTH_H_

#include <string>

#define SPOTIFY_DEFAULT_REDIRECT_PORT 8888
#define SPOTIFY_DEFAULT_REDIRECT_URI "http://127.0.0.1:8888/callback"

struct SpotifyHttpResponse {
  int status_code;
  std::string body;
  SpotifyHttpResponse() : status_code(0) {}
};

// Perform an HTTPS request using WinINet.
SpotifyHttpResponse SpotifyHttpRequest(const char *method,
                                       const char *host,
                                       const char *path,
                                       const char *headers,
                                       const std::string &body);

// URL-encode a string for query parameters or form bodies.
std::string SpotifyUrlEncode(const std::string &s);

// Windows DPAPI helpers for storing refresh tokens safely in Spotiamp.ini.
std::string SpotifyProtectToken(const std::string &plaintext);
std::string SpotifyUnprotectToken(const std::string &encoded);

// Run the OAuth 2.0 Authorization Code with PKCE flow:
//  1. Generates code_verifier, code_challenge (S256), and state.
//  2. Starts a temporary loopback listener on 127.0.0.1:port.
//  3. Opens the user's browser to accounts.spotify.com/authorize.
//  4. Waits for the /callback redirect and exchanges the code for tokens.
bool SpotifyOAuthPKCEFlow(const std::string &client_id,
                          int port,
                          std::string &out_access_token,
                          std::string &out_refresh_token,
                          int &out_expires_in,
                          std::string &out_error);

// Refresh an access token using a saved refresh token.
bool SpotifyRefreshAccessToken(const std::string &client_id,
                               const std::string &refresh_token,
                               std::string &out_access_token,
                               std::string &out_new_refresh_token,
                               int &out_expires_in,
                               std::string &out_error);

#endif  // SPOTIAMP_SPOTIFY_AUTH_H_
