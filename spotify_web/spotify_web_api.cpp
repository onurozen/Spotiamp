#include "stdafx.h"
extern "C" {
#include "tiny_spotify/tiny_spotify.h"
}
#include "spotify_auth.h"
#include "web_playback_host.h"
#include "json_min.h"

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#include <deque>

extern "C" void SpotiampLog(const char *fmt, ...);

static TspDebugLogger *g_debug_logger = NULL;

struct WebTrack {
  std::string uri;
  std::string name;
  std::string artist;
  std::string artist_uri;
  std::string album_uri;
  std::string image_url;
  int duration_sec;
  bool playable;

  WebTrack() : duration_sec(0), playable(true) {}
};

struct WebPlaylist {
  std::string uri;
  std::string id;
  std::string name;
  TspItemType type;
  int indent;
  bool writable;
  WebPlaylist() : type(kTspItemType_Playlist), indent(0), writable(false) {}
};

struct WebDevice {
  std::string id;
  std::string name;
  bool is_active;
  WebDevice() : is_active(false) {}
};

struct TspItem {
  WebTrack data;
};

struct TspItemList {
  Tsp *tsp;
  std::string uri;
  std::vector<TspItem *> items;
  int now_playing_index;
  TspItemList() : tsp(NULL), now_playing_index(-1) {}
  ~TspItemList() {
    for (size_t i = 0; i < items.size(); ++i) delete items[i];
  }
};

struct PendingEvent {
  TspCallbackEvent ev;
  void *source;
  void *param;
  bool free_image;
};

struct Job {
  enum Kind {
    kJobOAuthLogin,
    kJobTokenLogin,
    kJobFetchRootlist,
    kJobLoadItemList,
    kJobPlay,
    kJobPlayContext,
    kJobPause,
    kJobNext,
    kJobPrev,
    kJobSeek,
    kJobVolume,
    kJobShuffle,
    kJobRepeat,
    kJobTransferDevice,
    kJobPollPlayback,
    kJobDownloadImage,
    kJobAutoComplete
  };
  Kind kind;
  std::string s1;
  std::string s2;
  int i1;
  TspItemList *list;
  void *ptr;
  Job() : kind(kJobPollPlayback), i1(0), list(NULL), ptr(NULL) {}
};

struct Tsp {
  TspCallback *callback;
  void *context;
  CRITICAL_SECTION lock;
  HANDLE wake_event;
  HANDLE worker_thread;
  volatile bool quit;

  std::string client_id;
  std::string access_token;
  std::string refresh_token;
  std::string protected_refresh_token;
  std::string username;
  DWORD token_expiry_tick;

  bool connected;
  TspError conn_error;
  TspPlayState play_state;
  int volume;
  bool shuffle;
  bool repeat;
  int pos_ms;
  int dur_ms;
  DWORD last_pos_tick;
  bool has_now_playing;
  TspItem now_playing_item;
  std::string active_device_id;
  std::vector<WebDevice> devices;
  std::vector<WebPlaylist> rootlist;
  std::vector<std::string> autocomplete_results;
  std::string autocomplete_query;
  std::string search_uri_buf;
  std::string radio_uri_buf;
  std::string starred_uri_buf;

  TspItemList player_list;
  std::vector<TspItemList *> owned_lists;
  std::deque<PendingEvent> events;
  std::deque<Job> jobs;
  DWORD next_poll_tick;

  Tsp()
      : callback(NULL),
        context(NULL),
        wake_event(NULL),
        worker_thread(NULL),
        quit(false),
        token_expiry_tick(0),
        connected(false),
        conn_error(kTspErrorOk),
        play_state(kTspPlayState_Stopped),
        volume(65535),
        shuffle(false),
        repeat(false),
        pos_ms(0),
        dur_ms(-1),
        last_pos_tick(0),
        has_now_playing(false),
        next_poll_tick(0) {
    InitializeCriticalSection(&lock);
    wake_event = CreateEvent(NULL, FALSE, FALSE, NULL);
    player_list.tsp = this;
  }

  ~Tsp() {
    quit = true;
    SetEvent(wake_event);
    if (worker_thread) {
      WaitForSingleObject(worker_thread, 5000);
      CloseHandle(worker_thread);
    }
    for (size_t i = 0; i < owned_lists.size(); ++i) delete owned_lists[i];
    CloseHandle(wake_event);
    DeleteCriticalSection(&lock);
  }

  void PushEvent(TspCallbackEvent ev, void *source = NULL, void *param = NULL, bool free_image = false) {
    EnterCriticalSection(&lock);
    PendingEvent pe;
    pe.ev = ev;
    pe.source = source;
    pe.param = param;
    pe.free_image = free_image;
    events.push_back(pe);
    LeaveCriticalSection(&lock);
  }

  void PushJob(const Job &j) {
    EnterCriticalSection(&lock);
    jobs.push_back(j);
    LeaveCriticalSection(&lock);
    SetEvent(wake_event);
  }
};

static std::string ExtractIdFromUri(const std::string &uri, const char *prefix) {
  std::string p(prefix);
  if (uri.compare(0, p.size(), p) == 0) {
    return uri.substr(p.size());
  }
  return "";
}

static bool EnsureValidToken(Tsp *tsp) {
  std::string cid, rt;
  DWORD expiry = 0;
  bool need_refresh = false;
  EnterCriticalSection(&tsp->lock);
  cid = tsp->client_id;
  rt = tsp->refresh_token;
  expiry = tsp->token_expiry_tick;
  if (tsp->access_token.empty() || (expiry != 0 && (LONG)(expiry - GetTickCount()) < 60000)) {
    need_refresh = true;
  }
  LeaveCriticalSection(&tsp->lock);

  if (!need_refresh) return true;
  if (cid.empty() || rt.empty()) return false;

  std::string new_at, new_rt, err;
  int expires_in = 3600;
  if (!SpotifyRefreshAccessToken(cid, rt, new_at, new_rt, expires_in, err)) {
    return false;
  }

  std::string prot = SpotifyProtectToken(new_rt);
  EnterCriticalSection(&tsp->lock);
  tsp->access_token = new_at;
  tsp->refresh_token = new_rt;
  if (!prot.empty()) tsp->protected_refresh_token = prot;
  tsp->token_expiry_tick = GetTickCount() + (DWORD)(expires_in * 1000);
  LeaveCriticalSection(&tsp->lock);
  return true;
}

static SpotifyHttpResponse WebApiCall(Tsp *tsp, const char *method, const char *path, const std::string &body = "") {
  SpotifyHttpResponse resp;
  if (!EnsureValidToken(tsp)) {
    resp.status_code = 401;
    return resp;
  }
  std::string token;
  EnterCriticalSection(&tsp->lock);
  token = tsp->access_token;
  LeaveCriticalSection(&tsp->lock);

  std::string headers = "Authorization: Bearer " + token + "\r\n";
  if (!body.empty()) {
    headers += "Content-Type: application/json\r\n";
  }
  resp = SpotifyHttpRequest(method, "api.spotify.com", path, headers.c_str(), body);
  if (resp.status_code == 401) {
    // Force refresh once
    EnterCriticalSection(&tsp->lock);
    tsp->token_expiry_tick = 1;
    LeaveCriticalSection(&tsp->lock);
    if (EnsureValidToken(tsp)) {
      EnterCriticalSection(&tsp->lock);
      token = tsp->access_token;
      LeaveCriticalSection(&tsp->lock);
      headers = "Authorization: Bearer " + token + "\r\n";
      if (!body.empty()) headers += "Content-Type: application/json\r\n";
      resp = SpotifyHttpRequest(method, "api.spotify.com", path, headers.c_str(), body);
    }
  }
  if (resp.status_code != 200 && resp.status_code != 201 && resp.status_code != 202 && resp.status_code != 204) {
    std::string snippet = resp.body.substr(0, 256);
    SpotiampLog("[web] HTTP %d %s %s -> %s", resp.status_code, method, path, snippet.c_str());
  }
  return resp;
}

static bool ParseTrackJson(const JsonVal &t, WebTrack &out) {
  if (!t.is_object()) return false;
  out.uri = t.get_str("uri");
  out.name = t.get_str("name");
  out.duration_sec = t.get_int("duration_ms", 0) / 1000;
  out.playable = t.get_bool("is_playable", true);
  if (const JsonVal *artists = t.get_arr("artists")) {
    if (!artists->arr_val.empty()) {
      out.artist = artists->arr_val[0].get_str("name");
      out.artist_uri = artists->arr_val[0].get_str("uri");
    }
  }
  if (const JsonVal *album = t.get_obj("album")) {
    out.album_uri = album->get_str("uri");
    if (const JsonVal *imgs = album->get_arr("images")) {
      if (!imgs->arr_val.empty()) {
        out.image_url = imgs->arr_val[0].get_str("url");
      }
    }
  }
  return !out.uri.empty() || !out.name.empty();
}

static void HandleFetchProfile(Tsp *tsp) {
  SpotifyHttpResponse resp = WebApiCall(tsp, "GET", "/v1/me");
  if (resp.status_code == 200) {
    JsonVal root;
    if (json_min::Parse(resp.body, root)) {
      std::string name = root.get_str("display_name");
      if (name.empty()) name = root.get_str("id");
      EnterCriticalSection(&tsp->lock);
      tsp->username = name;
      LeaveCriticalSection(&tsp->lock);
      SpotiampLog("[web] Logged in as %s", name.c_str());
    }
  }
}

static void HandleFetchRootlist(Tsp *tsp) {
  std::vector<WebPlaylist> list;

  WebPlaylist liked;
  liked.uri = "spotify:collection:tracks";
  liked.id = "liked";
  liked.name = "Liked Songs";
  liked.type = kTspItemType_Playlist;
  list.push_back(liked);

  std::string path = "/v1/me/playlists?limit=50";
  for (int page = 0; page < 4 && !path.empty(); ++page) {
    SpotifyHttpResponse resp = WebApiCall(tsp, "GET", path.c_str());
    if (resp.status_code != 200) break;
    JsonVal root;
    if (!json_min::Parse(resp.body, root)) break;
    const JsonVal *items = root.get_arr("items");
    if (!items) break;
    for (size_t i = 0; i < items->arr_val.size(); ++i) {
      const JsonVal &pl = items->arr_val[i];
      WebPlaylist wp;
      wp.id = pl.get_str("id");
      wp.uri = pl.get_str("uri");
      wp.name = pl.get_str("name");
      wp.type = kTspItemType_Playlist;
      wp.writable = true;
      if (!wp.uri.empty()) list.push_back(wp);
    }
    std::string next = root.get_str("next");
    if (next.empty()) break;
    size_t pos = next.find("/v1/");
    path = (pos == std::string::npos) ? "" : next.substr(pos);
  }

  EnterCriticalSection(&tsp->lock);
  tsp->rootlist = list;
  LeaveCriticalSection(&tsp->lock);
  tsp->PushEvent(kTspCallbackEvent_RootlistChanged);
  SpotiampLog("[web] Loaded %d playlists", (int)list.size());
}

static void HandleLoadItemList(Tsp *tsp, TspItemList *list, const std::string &uri) {
  if (!list) return;
  std::vector<WebTrack> tracks;

  std::string pl_id = ExtractIdFromUri(uri, "spotify:playlist:");
  if (!pl_id.empty()) {
    std::string path = "/v1/playlists/" + pl_id + "/tracks?limit=100";
    SpotifyHttpResponse resp = WebApiCall(tsp, "GET", path.c_str());
    if (resp.status_code == 200) {
      JsonVal root;
      if (json_min::Parse(resp.body, root)) {
        if (const JsonVal *items = root.get_arr("items")) {
          for (size_t i = 0; i < items->arr_val.size(); ++i) {
            const JsonVal *tr = items->arr_val[i].get_obj("track");
            if (tr) {
              WebTrack wt;
              if (ParseTrackJson(*tr, wt)) tracks.push_back(wt);
            }
          }
        }
      }
    }
  } else if (uri == "spotify:collection:tracks") {
    SpotifyHttpResponse resp = WebApiCall(tsp, "GET", "/v1/me/tracks?limit=50");
    if (resp.status_code == 200) {
      JsonVal root;
      if (json_min::Parse(resp.body, root)) {
        if (const JsonVal *items = root.get_arr("items")) {
          for (size_t i = 0; i < items->arr_val.size(); ++i) {
            const JsonVal *tr = items->arr_val[i].get_obj("track");
            if (tr) {
              WebTrack wt;
              if (ParseTrackJson(*tr, wt)) tracks.push_back(wt);
            }
          }
        }
      }
    }
  } else if (uri.compare(0, 15, "spotify:search:") == 0) {
    std::string q = uri.substr(15);
    std::string path = "/v1/search?type=track&limit=30&q=" + SpotifyUrlEncode(q);
    SpotifyHttpResponse resp = WebApiCall(tsp, "GET", path.c_str());
    if (resp.status_code == 200) {
      JsonVal root;
      if (json_min::Parse(resp.body, root)) {
        if (const JsonVal *tracks_obj = root.get_obj("tracks")) {
          if (const JsonVal *items = tracks_obj->get_arr("items")) {
            for (size_t i = 0; i < items->arr_val.size(); ++i) {
              WebTrack wt;
              if (ParseTrackJson(items->arr_val[i], wt)) tracks.push_back(wt);
            }
          }
        }
      }
    }
  }

  EnterCriticalSection(&tsp->lock);
  for (size_t i = 0; i < list->items.size(); ++i) delete list->items[i];
  list->items.clear();
  list->uri = uri;
  for (size_t i = 0; i < tracks.size(); ++i) {
    TspItem *it = new TspItem();
    it->data = tracks[i];
    list->items.push_back(it);
  }
  LeaveCriticalSection(&tsp->lock);

  tsp->PushEvent(kTspCallbackEvent_ItemListUriChanged, list);
  tsp->PushEvent(kTspCallbackEvent_ItemListChanged, list);
  SpotiampLog("[web] Loaded %d items for %s", (int)tracks.size(), uri.c_str());
}

static void HandlePollPlayback(Tsp *tsp) {
  SpotifyHttpResponse resp = WebApiCall(tsp, "GET", "/v1/me/player");
  if (resp.status_code == 204) {
    EnterCriticalSection(&tsp->lock);
    tsp->play_state = kTspPlayState_Stopped;
    LeaveCriticalSection(&tsp->lock);
  } else if (resp.status_code == 200) {
    JsonVal root;
    if (json_min::Parse(resp.body, root)) {
      bool is_playing = root.get_bool("is_playing", false);
      int progress_ms = root.get_int("progress_ms", 0);
      bool shuffle_state = root.get_bool("shuffle_state", false);
      std::string repeat_state = root.get_str("repeat_state", "off");
      WebTrack wt;
      bool has_track = false;
      int dur_ms = -1;
      if (const JsonVal *item = root.get_obj("item")) {
        has_track = ParseTrackJson(*item, wt);
        dur_ms = item->get_int("duration_ms", -1);
      }
      int vol_pct = -1;
      std::string dev_id;
      if (const JsonVal *dev = root.get_obj("device")) {
        vol_pct = dev->get_int("volume_percent", -1);
        dev_id = dev->get_str("id");
      }

      bool track_changed = false;
      bool controls_changed = false;
      bool vol_changed = false;
      EnterCriticalSection(&tsp->lock);
      tsp->play_state = is_playing ? kTspPlayState_Playing : kTspPlayState_Paused;
      tsp->pos_ms = progress_ms;
      tsp->dur_ms = dur_ms;
      tsp->last_pos_tick = GetTickCount();
      if (tsp->shuffle != shuffle_state) {
        tsp->shuffle = shuffle_state;
        controls_changed = true;
      }
      bool rep = (repeat_state != "off");
      if (tsp->repeat != rep) {
        tsp->repeat = rep;
        controls_changed = true;
      }
      if (vol_pct >= 0) {
        int new_vol = (vol_pct * 65535) / 100;
        if (abs(new_vol - tsp->volume) > 1000) {
          tsp->volume = new_vol;
          vol_changed = true;
        }
      }
      if (!dev_id.empty()) tsp->active_device_id = dev_id;
      if (has_track && (!tsp->has_now_playing || tsp->now_playing_item.data.uri != wt.uri)) {
        tsp->now_playing_item.data = wt;
        tsp->has_now_playing = true;
        track_changed = true;
      }
      LeaveCriticalSection(&tsp->lock);

      if (track_changed) tsp->PushEvent(kTspCallbackEvent_NowPlayingChanged);
      if (controls_changed) tsp->PushEvent(kTspCallbackEvent_PlayControlsChanged);
      if (vol_changed) tsp->PushEvent(kTspCallbackEvent_VolumeChanged);
    }
  }

  // Also refresh available Spotify Connect devices
  SpotifyHttpResponse dresp = WebApiCall(tsp, "GET", "/v1/me/player/devices");
  if (dresp.status_code == 200) {
    JsonVal root;
    if (json_min::Parse(dresp.body, root)) {
      std::vector<WebDevice> devs;
      if (const JsonVal *arr = root.get_arr("devices")) {
        for (size_t i = 0; i < arr->arr_val.size(); ++i) {
          const JsonVal &d = arr->arr_val[i];
          WebDevice wd;
          wd.id = d.get_str("id");
          wd.name = d.get_str("name");
          wd.is_active = d.get_bool("is_active", false);
          if (!wd.id.empty()) devs.push_back(wd);
        }
      }
      EnterCriticalSection(&tsp->lock);
      tsp->devices = devs;
      LeaveCriticalSection(&tsp->lock);
      tsp->PushEvent(kTspCallbackEvent_RemoteDeviceChanged);
    }
  }
}

static void HandleDownloadImage(Tsp *tsp, const std::string &url, void *tag) {
  if (url.compare(0, 8, "https://") != 0) return;
  std::string rest = url.substr(8);
  size_t slash = rest.find('/');
  if (slash == std::string::npos) return;
  std::string host = rest.substr(0, slash);
  std::string path = rest.substr(slash);

  SpotifyHttpResponse resp = SpotifyHttpRequest("GET", host.c_str(), path.c_str(), NULL, "");
  TspImageDownloadResult *res = (TspImageDownloadResult *)malloc(sizeof(TspImageDownloadResult));
  if (!res) return;
  memset(res, 0, sizeof(*res));
  if (resp.status_code == 200 && !resp.body.empty()) {
    unsigned char *buf = (unsigned char *)malloc(resp.body.size());
    if (buf) {
      memcpy(buf, resp.body.data(), resp.body.size());
      res->error = kTspErrorOk;
      res->data = buf;
      res->data_size = resp.body.size();
    } else {
      res->error = kTspErrorMemory;
    }
  } else {
    res->error = kTspErrorNotFound;
  }
  tsp->PushEvent(kTspCallbackEvent_ImageDownload, tag, res, true);
}

static DWORD WINAPI WorkerProc(PVOID arg) {
  Tsp *tsp = (Tsp *)arg;
  while (!tsp->quit) {
    Job job;
    bool has_job = false;
    EnterCriticalSection(&tsp->lock);
    if (!tsp->jobs.empty()) {
      job = tsp->jobs.front();
      tsp->jobs.pop_front();
      has_job = true;
    }
    bool connected = tsp->connected;
    DWORD now = GetTickCount();
    bool do_poll = connected && (LONG)(now - tsp->next_poll_tick) >= 0;
    if (do_poll) tsp->next_poll_tick = now + 2000;
    LeaveCriticalSection(&tsp->lock);

    if (!has_job) {
      if (do_poll) {
        HandlePollPlayback(tsp);
        continue;
      }
      WaitForSingleObject(tsp->wake_event, 500);
      continue;
    }

    switch (job.kind) {
    case Job::kJobOAuthLogin: {
      std::string cid = job.s1;
      std::string at, rt, err;
      int expires_in = 3600;
      if (SpotifyOAuthPKCEFlow(cid, SPOTIFY_DEFAULT_REDIRECT_PORT, at, rt, expires_in, err)) {
        std::string prot = SpotifyProtectToken(rt);
        EnterCriticalSection(&tsp->lock);
        tsp->client_id = cid;
        tsp->access_token = at;
        tsp->refresh_token = rt;
        tsp->protected_refresh_token = prot;
        tsp->token_expiry_tick = GetTickCount() + (DWORD)(expires_in * 1000);
        tsp->connected = true;
        tsp->conn_error = kTspErrorOk;
        tsp->next_poll_tick = GetTickCount() + 500;
        LeaveCriticalSection(&tsp->lock);
        HandleFetchProfile(tsp);
        tsp->PushEvent(kTspCallbackEvent_Connected);
        WebPlaybackHostLaunchBrowser();
        HandleFetchRootlist(tsp);
        HandlePollPlayback(tsp);
      } else {
        SpotiampLog("[oauth] Login failed: %s", err.c_str());
        EnterCriticalSection(&tsp->lock);
        tsp->connected = false;
        tsp->conn_error = kTspErrorBadCredentials;
        LeaveCriticalSection(&tsp->lock);
        tsp->PushEvent(kTspCallbackEvent_LoginError);
      }
      break;
    }
    case Job::kJobTokenLogin: {
      std::string cid = job.s1;
      std::string rt = SpotifyUnprotectToken(job.s2);
      if (rt.empty()) rt = job.s2;
      std::string at, new_rt, err;
      int expires_in = 3600;
      if (!cid.empty() && !rt.empty() && SpotifyRefreshAccessToken(cid, rt, at, new_rt, expires_in, err)) {
        std::string prot = SpotifyProtectToken(new_rt);
        EnterCriticalSection(&tsp->lock);
        tsp->client_id = cid;
        tsp->access_token = at;
        tsp->refresh_token = new_rt;
        tsp->protected_refresh_token = prot;
        tsp->token_expiry_tick = GetTickCount() + (DWORD)(expires_in * 1000);
        tsp->connected = true;
        tsp->conn_error = kTspErrorOk;
        tsp->next_poll_tick = GetTickCount() + 500;
        LeaveCriticalSection(&tsp->lock);
        HandleFetchProfile(tsp);
        tsp->PushEvent(kTspCallbackEvent_Connected);
        WebPlaybackHostLaunchBrowser();
        HandleFetchRootlist(tsp);
        HandlePollPlayback(tsp);
      } else {
        EnterCriticalSection(&tsp->lock);
        tsp->connected = false;
        tsp->conn_error = kTspErrorBadCredentials;
        LeaveCriticalSection(&tsp->lock);
        tsp->PushEvent(kTspCallbackEvent_LoginError);
      }
      break;
    }
    case Job::kJobFetchRootlist:
      HandleFetchRootlist(tsp);
      break;
    case Job::kJobLoadItemList:
      HandleLoadItemList(tsp, job.list, job.s1);
      break;
    case Job::kJobPlay:
      WebApiCall(tsp, "PUT", "/v1/me/player/play", job.s1);
      tsp->PushEvent(kTspCallbackEvent_Resume);
      HandlePollPlayback(tsp);
      break;
    case Job::kJobPlayContext: {
      std::string body = "{\"context_uri\":\"" + json_min::Escape(job.s1) + "\"";
      if (job.i1 >= 0) {
        char buf[64];
        snprintf(buf, sizeof(buf), ",\"offset\":{\"position\":%d}", job.i1);
        body += buf;
      }
      body += "}";
      WebApiCall(tsp, "PUT", "/v1/me/player/play", body);
      HandlePollPlayback(tsp);
      break;
    }
    case Job::kJobPause:
      WebApiCall(tsp, "PUT", "/v1/me/player/pause");
      tsp->PushEvent(kTspCallbackEvent_Pause);
      HandlePollPlayback(tsp);
      break;
    case Job::kJobNext:
      WebApiCall(tsp, "POST", "/v1/me/player/next");
      HandlePollPlayback(tsp);
      break;
    case Job::kJobPrev:
      WebApiCall(tsp, "POST", "/v1/me/player/previous");
      HandlePollPlayback(tsp);
      break;
    case Job::kJobSeek: {
      char path[128];
      snprintf(path, sizeof(path), "/v1/me/player/seek?position_ms=%d", job.i1 < 0 ? 0 : job.i1);
      WebApiCall(tsp, "PUT", path);
      HandlePollPlayback(tsp);
      break;
    }
    case Job::kJobVolume: {
      int pct = job.i1;
      if (pct < 0) pct = 0;
      if (pct > 100) pct = 100;
      char path[128];
      snprintf(path, sizeof(path), "/v1/me/player/volume?volume_percent=%d", pct);
      WebApiCall(tsp, "PUT", path);
      break;
    }
    case Job::kJobShuffle: {
      char path[128];
      snprintf(path, sizeof(path), "/v1/me/player/shuffle?state=%s", job.i1 ? "true" : "false");
      WebApiCall(tsp, "PUT", path);
      break;
    }
    case Job::kJobRepeat: {
      char path[128];
      snprintf(path, sizeof(path), "/v1/me/player/repeat?state=%s", job.i1 ? "context" : "off");
      WebApiCall(tsp, "PUT", path);
      break;
    }
    case Job::kJobTransferDevice: {
      if (!job.s1.empty()) {
        std::string body = "{\"device_ids\":[\"" + json_min::Escape(job.s1) + "\"],\"play\":true}";
        WebApiCall(tsp, "PUT", "/v1/me/player", body);
        HandlePollPlayback(tsp);
      }
      break;
    }
    case Job::kJobPollPlayback:
      HandlePollPlayback(tsp);
      break;
    case Job::kJobDownloadImage:
      HandleDownloadImage(tsp, job.s1, job.ptr);
      break;
    case Job::kJobAutoComplete: {
      std::string path = "/v1/search?type=track&limit=10&q=" + SpotifyUrlEncode(job.s1);
      SpotifyHttpResponse resp = WebApiCall(tsp, "GET", path.c_str());
      std::vector<std::string> res;
      if (resp.status_code == 200) {
        JsonVal root;
        if (json_min::Parse(resp.body, root)) {
          if (const JsonVal *tr = root.get_obj("tracks")) {
            if (const JsonVal *items = tr->get_arr("items")) {
              for (size_t i = 0; i < items->arr_val.size(); ++i) {
                std::string n = items->arr_val[i].get_str("name");
                if (!n.empty()) res.push_back(n);
              }
            }
          }
        }
      }
      EnterCriticalSection(&tsp->lock);
      tsp->autocomplete_results = res;
      LeaveCriticalSection(&tsp->lock);
      tsp->PushEvent(kTspCallbackEvent_AutoComplete);
      break;
    }
    }
  }
  return 0;
}

static std::string GetCurrentTokenForPlayer(void *ctx) {
  Tsp *tsp = (Tsp *)ctx;
  if (!tsp) return "";
  EnsureValidToken(tsp);
  EnterCriticalSection(&tsp->lock);
  std::string tok = tsp->access_token;
  LeaveCriticalSection(&tsp->lock);
  return tok;
}

extern "C" {

Tsp *TspCreate5(const char *ident,
                TspCallback *callback, void *context,
                const void *appkey, size_t appkey_size,
                const char *user_agent,
                int flags, TspMemoryLimits *limits, TspOs *os) {
  Tsp *tsp = new Tsp();
  tsp->callback = callback;
  tsp->context = context;
  WebPlaybackHostStart(&GetCurrentTokenForPlayer, tsp);
  DWORD tid = 0;
  tsp->worker_thread = CreateThread(NULL, 0, WorkerProc, tsp, 0, &tid);
  return tsp;
}

void TspDestroy(Tsp *tsp) {
  WebPlaybackHostStop();
  delete tsp;
}

TspError TspLogin(Tsp *tsp, const char *username, const char *password, int flags) {
  if (!tsp) return kTspErrorInvalidFormat;
  Job j;
  int cred_type = flags & 0xFF;
  if (cred_type == kTspCredentialType_OAuth) {
    j.kind = Job::kJobOAuthLogin;
    j.s1 = username ? username : "";  // client_id
    tsp->PushJob(j);
    return kTspErrorOk;
  } else if (cred_type == kTspCredentialType_Token) {
    j.kind = Job::kJobTokenLogin;
    j.s1 = username ? username : "";  // client_id
    j.s2 = password ? password : "";  // protected refresh token
    tsp->PushJob(j);
    return kTspErrorOk;
  }
  j.kind = Job::kJobOAuthLogin;
  j.s1 = username ? username : "";
  tsp->PushJob(j);
  return kTspErrorOk;
}

void TspLogout(Tsp *tsp, int flags) {
  if (!tsp) return;
  EnterCriticalSection(&tsp->lock);
  tsp->connected = false;
  tsp->access_token.clear();
  tsp->refresh_token.clear();
  tsp->protected_refresh_token.clear();
  tsp->username.clear();
  LeaveCriticalSection(&tsp->lock);
}

TspError TspGetCredentialToken(Tsp *tsp, char *token, int token_size) {
  if (!tsp || !token || token_size <= 0) return kTspErrorInvalidFormat;
  EnterCriticalSection(&tsp->lock);
  std::string tok = tsp->protected_refresh_token;
  LeaveCriticalSection(&tsp->lock);
  if (tok.empty() || (int)tok.size() + 1 > token_size) return kTspErrorNotFound;
  memcpy(token, tok.c_str(), tok.size() + 1);
  return kTspErrorOk;
}

const char *TspGetVersionString() { return "Spotiamp WebAPI/PKCE 2.0"; }
TspError TspSetDisplayName(Tsp *tsp, const char *display_name) { return kTspErrorOk; }
TspOs *TspGetOs(Tsp *tsp) { return NULL; }
void TspSetOffline(Tsp *tsp, TspBool offline) {}
TspError TspInitializeStorage(Tsp *tsp, TspUint64 max_size, const char *path) { return kTspErrorOk; }
void TspSetDebugLogger(TspDebugLogger *logger) { g_debug_logger = logger; }
TspBool TspIsConnected(Tsp *tsp) { return tsp && tsp->connected; }
TspError TspGetConnectionError(Tsp *tsp) { return tsp ? tsp->conn_error : kTspErrorOk; }

int TspDoWork(Tsp *tsp) {
  if (!tsp || !tsp->callback) return 100;
  std::deque<PendingEvent> batch;
  EnterCriticalSection(&tsp->lock);
  batch.swap(tsp->events);
  LeaveCriticalSection(&tsp->lock);
  for (size_t i = 0; i < batch.size(); ++i) {
    tsp->callback(tsp->context, batch[i].ev, batch[i].source, batch[i].param);
    if (batch[i].free_image && batch[i].param) {
      TspImageDownloadResult *res = (TspImageDownloadResult *)batch[i].param;
      if (res->data) free((void *)res->data);
      free(res);
    }
  }
  return 100;
}

TspError TspWaitForNetworkEvents(Tsp *tsp, int max_wait) {
  if (max_wait > 0) Sleep(max_wait > 100 ? 100 : max_wait);
  return kTspErrorOk;
}

TspError TspSetAudioCallback(Tsp *tsp, TspAudioCallback *cb, void *context) { return kTspErrorOk; }
TspBool TspEnableAudioThreading(Tsp *tsp, TspMutex *mutex) { return false; }
TspBool TspAudioThreadingDoWork(Tsp *tsp) { return false; }
TspError TspSetTargetBitrate(Tsp *tsp, TspBitrate bitrate) { return kTspErrorOk; }
void TspPlayerSetEqualizer(Tsp *tsp, int enable, float pregain, const float bands[10]) {}

// Shoutcast stubs (no raw PCM stream in Spotify Connect mode)
struct Shoutcast;
Shoutcast *ShoutcastCreate(Tsp *tsp) { return NULL; }
void ShoutcastDestroy(Shoutcast *sc) {}
int ShoutcastListen(Shoutcast *sc, int port) { return 0; }
int ShoutcastNumClients(Shoutcast *sc) { return 0; }
int ShoutcastWavPush(Shoutcast *sc, int flags, const TspSampleType *data, int size,
                     const TspSampleFormat *format, int *samples_buffered) { return 0; }
void ShoutcastSetNowPlaying(Shoutcast *sc, TspItem *item) {}

// Rootlist / Playlists
int TspGetRootlistCount(Tsp *tsp) {
  if (!tsp) return 0;
  EnterCriticalSection(&tsp->lock);
  int n = (int)tsp->rootlist.size();
  LeaveCriticalSection(&tsp->lock);
  return n;
}
int TspGetRootlistIndent(Tsp *tsp, int idx) { return 0; }
const char *TspGetRootlistName(Tsp *tsp, int idx) {
  if (!tsp) return "";
  EnterCriticalSection(&tsp->lock);
  const char *r = (idx >= 0 && idx < (int)tsp->rootlist.size()) ? tsp->rootlist[idx].name.c_str() : "";
  LeaveCriticalSection(&tsp->lock);
  return r;
}
TspItemType TspGetRootlistType(Tsp *tsp, int idx) { return kTspItemType_Playlist; }
const char *TspGetRootlistUri(Tsp *tsp, int idx) {
  if (!tsp) return "";
  EnterCriticalSection(&tsp->lock);
  const char *r = (idx >= 0 && idx < (int)tsp->rootlist.size()) ? tsp->rootlist[idx].uri.c_str() : "";
  LeaveCriticalSection(&tsp->lock);
  return r;
}
int TspGetRootlistUriInfo(Tsp *tsp, int idx) { return 0; }
TspError TspPlaylistSimpleModify(Tsp *tsp, const char *playlist_uri,
                                 const char * const *items, int num_items, int action) {
  return kTspErrorOk;
}

// URIs
const char *TspGetSearchUri(Tsp *tsp, const char *query) {
  if (!tsp) return "";
  tsp->search_uri_buf = std::string("spotify:search:") + (query ? query : "");
  return tsp->search_uri_buf.c_str();
}
const char *TspGetRadioUri(Tsp *tsp, const char *uri) {
  if (!tsp) return "";
  tsp->radio_uri_buf = uri ? uri : "";
  return tsp->radio_uri_buf.c_str();
}
const char *TspGetStarredUri(Tsp *tsp, const char *username) {
  if (!tsp) return "";
  tsp->starred_uri_buf = "spotify:collection:tracks";
  return tsp->starred_uri_buf.c_str();
}

// Item list API
TspItemList *TspPlayerGetItemList(Tsp *tsp) { return tsp ? &tsp->player_list : NULL; }
TspItemList *TspItemListCreate(Tsp *tsp, int item_size) {
  if (!tsp) return NULL;
  TspItemList *l = new TspItemList();
  l->tsp = tsp;
  EnterCriticalSection(&tsp->lock);
  tsp->owned_lists.push_back(l);
  LeaveCriticalSection(&tsp->lock);
  return l;
}
TspError TspItemListLoad(TspItemList *tl, const char *uri, int load_offset) {
  if (!tl || !tl->tsp || !uri) return kTspErrorInvalidFormat;
  Job j;
  j.kind = Job::kJobLoadItemList;
  j.list = tl;
  j.s1 = uri;
  tl->tsp->PushJob(j);
  return kTspErrorOk;
}
TspError TspItemListLoadRange(TspItemList *tl, int first_item, int num_items) { return kTspErrorOk; }
const char *TspItemListGetUri(TspItemList *tl) { return tl ? tl->uri.c_str() : ""; }
int TspItemListGetTotalLength(TspItemList *tl) { return tl ? (int)tl->items.size() : 0; }
int TspItemListGetLastVisibleItem(TspItemList *tl) { return tl ? (int)tl->items.size() : 0; }
int TspItemListGetNowPlayingIndex(TspItemList *tl) { return tl ? tl->now_playing_index : -1; }
int TspItemListGetIndent(TspItemList *tl, int i) { return 0; }
TspItem *TspItemListGetItem(TspItemList *tl, int n) {
  if (!tl || n < 0 || n >= (int)tl->items.size()) return NULL;
  return tl->items[n];
}
TspError TspItemListCopyFrom(TspItemList *tl, TspItemList *src) {
  if (!tl || !src || tl == src) return kTspErrorOk;
  for (size_t i = 0; i < tl->items.size(); ++i) delete tl->items[i];
  tl->items.clear();
  tl->uri = src->uri;
  tl->now_playing_index = src->now_playing_index;
  for (size_t i = 0; i < src->items.size(); ++i) {
    TspItem *it = new TspItem(*src->items[i]);
    tl->items.push_back(it);
  }
  return kTspErrorOk;
}
void TspItemListSetFolderOpen(TspItemList *tl, int i, int open) {}
void TspItemListSetRadioTracks(TspItemList *tl) {}

// Item getters
const char *TspItemGetName(TspItem *item) { return item ? item->data.name.c_str() : ""; }
const char *TspItemGetArtistName(TspItem *item) { return item ? item->data.artist.c_str() : ""; }
const char *TspItemGetArtistUri(TspItem *item, Tsp *tsp) { return item ? item->data.artist_uri.c_str() : ""; }
const char *TspItemGetAlbumUri(TspItem *item, Tsp *tsp) { return item ? item->data.album_uri.c_str() : ""; }
const char *TspItemGetUri(TspItem *item, Tsp *tsp) { return item ? item->data.uri.c_str() : ""; }
const char *TspItemGetImageUri(TspItem *item, Tsp *tsp) { return item ? item->data.image_url.c_str() : ""; }
int TspItemGetLength(TspItem *item) { return item ? item->data.duration_sec : 0; }
TspItemType TspItemGetType(TspItem *item) { return kTspItemType_Track; }
TspBool TspItemIsPlayable(TspItem *item) { return item && item->data.playable; }

// Image download
TspError TspDownloadImage(Tsp *tsp, const char *image_uri, void *source_ptr, TspImageQuality quality) {
  if (!tsp || !image_uri || !*image_uri) return kTspErrorInvalidFormat;
  Job j;
  j.kind = Job::kJobDownloadImage;
  j.s1 = image_uri;
  j.ptr = source_ptr;
  tsp->PushJob(j);
  return kTspErrorOk;
}

// Playback controls
TspPlayState TspPlayerGetState(Tsp *tsp) { return tsp ? tsp->play_state : kTspPlayState_Stopped; }
TspBool TspPlayerIsLoading(Tsp *tsp) { return false; }
int TspPlayerGetBitrate(Tsp *tsp) { return (tsp && tsp->play_state == kTspPlayState_Playing) ? 320 : 0; }
int TspPlayerGetDurationMs(Tsp *tsp) { return tsp ? tsp->dur_ms : -1; }
int TspPlayerGetDuration(Tsp *tsp) { return (tsp && tsp->dur_ms > 0) ? tsp->dur_ms / 1000 : -1; }
int TspPlayerGetPositionMs(Tsp *tsp) {
  if (!tsp) return 0;
  int p = tsp->pos_ms;
  if (tsp->play_state == kTspPlayState_Playing && tsp->last_pos_tick) {
    p += (int)(GetTickCount() - tsp->last_pos_tick);
  }
  if (tsp->dur_ms > 0 && p > tsp->dur_ms) p = tsp->dur_ms;
  return p;
}
int TspPlayerGetPosition(Tsp *tsp) { return TspPlayerGetPositionMs(tsp) / 1000; }
int TspPlayerGetVolume(Tsp *tsp) { return tsp ? tsp->volume : 65535; }
int TspPlayerGetShuffle(Tsp *tsp) { return (tsp && tsp->shuffle) ? 1 : 0; }
int TspPlayerGetRepeat(Tsp *tsp) { return (tsp && tsp->repeat) ? 1 : 0; }
TspItem *TspPlayerGetNowPlaying(Tsp *tsp) { return (tsp && tsp->has_now_playing) ? &tsp->now_playing_item : NULL; }

void TspPlayerPlay(Tsp *tsp) {
  if (!tsp) return;
  Job j; j.kind = Job::kJobPlay; tsp->PushJob(j);
}
void TspPlayerPause(Tsp *tsp) {
  if (!tsp) return;
  Job j; j.kind = Job::kJobPause; tsp->PushJob(j);
}
void TspPlayerStop(Tsp *tsp) {
  if (!tsp) return;
  Job j; j.kind = Job::kJobPause; tsp->PushJob(j);
}
void TspPlayerNextTrack(Tsp *tsp) {
  if (!tsp) return;
  Job j; j.kind = Job::kJobNext; tsp->PushJob(j);
}
void TspPlayerPrevTrack(Tsp *tsp) {
  if (!tsp) return;
  Job j; j.kind = Job::kJobPrev; tsp->PushJob(j);
}
TspError TspPlayerSeek(Tsp *tsp, int position_ms) {
  if (!tsp) return kTspErrorInvalidFormat;
  Job j; j.kind = Job::kJobSeek; j.i1 = position_ms; tsp->PushJob(j);
  return kTspErrorOk;
}
TspError TspPlayerSetVolume(Tsp *tsp, int volume) {
  if (!tsp) return kTspErrorInvalidFormat;
  if (volume < 0) volume = 0;
  if (volume > 65535) volume = 65535;
  tsp->volume = volume;
  Job j; j.kind = Job::kJobVolume; j.i1 = (volume * 100) / 65535; tsp->PushJob(j);
  return kTspErrorOk;
}
TspError TspPlayerSetShuffle(Tsp *tsp, int shuffle) {
  if (!tsp) return kTspErrorInvalidFormat;
  tsp->shuffle = shuffle != 0;
  Job j; j.kind = Job::kJobShuffle; j.i1 = shuffle ? 1 : 0; tsp->PushJob(j);
  return kTspErrorOk;
}
TspError TspPlayerSetRepeat(Tsp *tsp, int repeat) {
  if (!tsp) return kTspErrorInvalidFormat;
  tsp->repeat = repeat != 0;
  Job j; j.kind = Job::kJobRepeat; j.i1 = repeat ? 1 : 0; tsp->PushJob(j);
  return kTspErrorOk;
}
void TspPlayerSetNowPlayingIndex(Tsp *tsp, int track) {
  if (tsp) tsp->player_list.now_playing_index = track;
}
TspError TspPlayerPlayContext(Tsp *tsp, const char *context_uri, const char *track_uri, int index) {
  if (!tsp || !context_uri) return kTspErrorInvalidFormat;
  Job j;
  j.kind = Job::kJobPlayContext;
  j.s1 = context_uri;
  j.i1 = index;
  tsp->PushJob(j);
  return kTspErrorOk;
}
void TspPlayerPlayItemList(Tsp *tsp, TspItemList *tl, int index) {
  if (!tsp || !tl) return;
  TspItemListCopyFrom(&tsp->player_list, tl);
  tsp->player_list.now_playing_index = index;
  if (!tl->uri.empty() && tl->uri.compare(0, 17, "spotify:playlist:") == 0) {
    TspPlayerPlayContext(tsp, tl->uri.c_str(), NULL, index);
    return;
  }
  TspItem *it = TspItemListGetItem(tl, index);
  if (it && !it->data.uri.empty()) {
    Job j;
    j.kind = Job::kJobPlay;
    j.s1 = "{\"uris\":[\"" + json_min::Escape(it->data.uri) + "\"]}";
    tsp->PushJob(j);
  }
}

// Remote devices (Spotify Connect)
const char *TspGetRemoteDeviceId(Tsp *tsp, int index) {
  if (!tsp) return NULL;
  EnterCriticalSection(&tsp->lock);
  const char *r = (index >= 0 && index < (int)tsp->devices.size()) ? tsp->devices[index].id.c_str() : NULL;
  LeaveCriticalSection(&tsp->lock);
  return r;
}
const char *TspGetRemoteDeviceName(Tsp *tsp, int index) {
  if (!tsp) return NULL;
  EnterCriticalSection(&tsp->lock);
  const char *r = (index >= 0 && index < (int)tsp->devices.size()) ? tsp->devices[index].name.c_str() : NULL;
  LeaveCriticalSection(&tsp->lock);
  return r;
}
int TspGetActiveRemoteDevice(Tsp *tsp) {
  if (!tsp) return -1;
  EnterCriticalSection(&tsp->lock);
  int idx = -1;
  for (size_t i = 0; i < tsp->devices.size(); ++i) {
    if (tsp->devices[i].is_active || tsp->devices[i].id == tsp->active_device_id) {
      idx = (int)i;
      break;
    }
  }
  LeaveCriticalSection(&tsp->lock);
  return idx;
}
void TspPlayerSetDevice(Tsp *tsp, const char *device_id, int flags) {
  if (!tsp || !device_id || device_id == kTspDeviceIdAuto) return;
  Job j;
  j.kind = Job::kJobTransferDevice;
  j.s1 = device_id;
  tsp->PushJob(j);
}

// Autocomplete
void TspAutoComplete(Tsp *tsp, const char *prefix) {
  if (!tsp || !prefix) return;
  Job j;
  j.kind = Job::kJobAutoComplete;
  j.s1 = prefix;
  tsp->PushJob(j);
}
const char *TspAutoCompleteGetResult(Tsp *tsp, int i) {
  if (!tsp) return NULL;
  EnterCriticalSection(&tsp->lock);
  const char *r = (i >= 0 && i < (int)tsp->autocomplete_results.size()) ? tsp->autocomplete_results[i].c_str() : NULL;
  LeaveCriticalSection(&tsp->lock);
  return r;
}

}  // extern "C"
