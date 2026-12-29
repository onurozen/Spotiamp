#ifndef SPOTIAMP_WEB_PLAYBACK_HOST_H_
#define SPOTIAMP_WEB_PLAYBACK_HOST_H_

#include <string>

#define SPOTIAMP_PLAYER_PORT 8889

typedef std::string (*SpotifyTokenProviderFn)(void *ctx);

// Start the local loopback HTTP server on 127.0.0.1:8889 serving the
// Spotify Web Playback SDK host page and /token endpoint.
bool WebPlaybackHostStart(SpotifyTokenProviderFn token_fn, void *ctx);

// Stop the local loopback HTTP server.
void WebPlaybackHostStop();

// Open the Web Playback SDK player page in Edge/Chrome app mode (or default browser).
void WebPlaybackHostLaunchBrowser();

#endif  // SPOTIAMP_WEB_PLAYBACK_HOST_H_
