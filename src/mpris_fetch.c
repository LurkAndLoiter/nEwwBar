/*  _               _        _              _ _          _ _
 * | |   _   _ _ __| | __   / \   _ __   __| | |    ___ (_) |_ ___ _ __
 * | |  | | | | '__| |/ /  / _ \ | '_ \ / _` | |   / _ \| | __/ _ \ '__|
 * | |__| |_| | |  |   <  / ___ \| | | | (_| | |__| (_) | | ||  __/ |
 * |_____\__,_|_|  |_|\_\/_/   \_\_| |_|\__,_|_____\___/|_|\__\___|_|
 * ____________________________________________________________________________
 * ----------------------------------------------------------------------------
 * Copyright 2025 LurkAndLoiter.
 * ____________________________________________________________________________
 *  __  __ ___ _____   _     _
 * |  \/  |_ _|_   _| | |   (_) ___ ___ _ __  ___  ___
 * | |\/| || |  | |   | |   | |/ __/ _ \ '_ \/ __|/ _ \
 * | |  | || |  | |   | |___| | (_|  __/ | | \__ \  __/
 * |_|  |_|___| |_|   |_____|_|\___\___|_| |_|___/\___|
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to
 * deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 * ____________________________________________________________________________
 * ----------------------------------------------------------------------------
 * "Zetus Lupetus" "Omelette du fromage" "You're killing me smalls" "Ugh As If"
 * "Hey. Listen!" "Do a barrel roll!" "Dear Darla, I hate your stinking guts."
 * "If we listen to each other's hearts. We'll find we're never too far apart."
 * ____________________________________________________________________________
 */

#include <dbus/dbus.h>
#include <glib.h>
#include <json-glib/json-glib.h>
#include <playerctl/playerctl.h>
#include <pulse/glib-mainloop.h>
#include <pulse/pulseaudio.h>
#include <sys/types.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>
#include <sys/stat.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>

#ifdef DEBUG
#define DEBUG_MSG(fmt, ...)                                                    \
  do {                                                                         \
    printf(fmt "\n", ##__VA_ARGS__);                                           \
  } while (0)
static const gchar *safe_str(const gchar *s) { return s ? s : ""; }
#else
#define DEBUG_MSG(fmt, ...)                                                    \
  do {                                                                         \
  } while (0)
#endif

/* Small helpers */
static unsigned int pa_volume_to_percent(const pa_cvolume *v) {
  guint32 avg = pa_cvolume_avg(v);
  return (avg * 100 + PA_VOLUME_NORM / 2) / PA_VOLUME_NORM;
}

/* Structure to hold player data */
typedef struct {
  gchar *name;
  gchar *display_name;
  gchar *instance;
  gchar *media_name;
  pid_t busPID;
  gint source;
  PlayerctlPlayer *player;
  /* Cached MediaPlayer2 properties */
  gboolean can_quit;
  /* Cached player properties */
  gboolean can_control;
  gboolean can_go_next;
  gboolean can_go_previous;
  gboolean can_pause;
  gboolean can_play;
  gboolean can_seek;
  gint64 position;
  /* Cached metadata */
  gchar *title;
  gchar *album;
  gchar *artist;
  gchar *art_url;
  gint64 length;
  /* Shuffle and loop */
  gint shuffle;
  gint loop_status;
  gint playback_status;
  /* PulseAudio fields */
  guint32 index;
  guint32 sink;
  guint32 volume;
  gboolean mute;
  /* Polling timeout ID for artUrl */
  guint art_url_watch_id;
} PlayerData;

/* Structure to hold PulseAudio context and data */
typedef struct {
  pa_context *context;
  pa_glib_mainloop *mainloop;
  GList **players;
} PulseData;

/* Structure to hold artUrl match data */
typedef struct {
  PlayerData *player_data;
  PulseData *pulse;
} ArtUrlWatchData;

/* Store last JSON output for change detection */
static gchar *last_json_output = NULL;
static guint debounce_timeout_id = 0;

/* Forward declarations */
static void player_data_free(gpointer data);
static void print_player_list(GList *players, gboolean force_output);
static void update_metadata(PlayerData *data, PulseData *pulse);

void cleanup_art_url_watch(PlayerData *data) {
  if (!data || data->art_url_watch_id == 0) {
    return;
  }

  DEBUG_MSG("INFO:  Art Url watch cleanup: %s", data->instance);
  g_source_remove(data->art_url_watch_id);
  data->art_url_watch_id = 0;
}

static gboolean on_art_file_created(GIOChannel *source, GIOCondition condition,
                                    gpointer user_data) {
  (void)condition;
  ArtUrlWatchData *watch_data = user_data;
  if (!watch_data) {
    return G_SOURCE_REMOVE;
  }

  char buf[4096];
  ssize_t len = read(g_io_channel_unix_get_fd(source), buf, sizeof(buf));

  if (len <= 0) {
    g_free(watch_data);
    return G_SOURCE_REMOVE;
  }

  char *ptr = buf;
  char *end = buf + len;
  while (ptr + (ssize_t)sizeof(struct inotify_event) <= end) {
    struct inotify_event *event = (struct inotify_event *)ptr;
    if ((char *)event + sizeof(struct inotify_event) + event->len > end) {
      break;
    }

    if ((event->mask & IN_CLOSE_WRITE) && event->len > 0 &&
        watch_data->player_data->art_url) {
      char *filename = g_path_get_basename(watch_data->player_data->art_url);
      if (g_strcmp0(event->name, filename) == 0) {
        DEBUG_MSG("INFO:  Player %s: artUrl file %s created via inotify",
                  safe_str(watch_data->player_data->name),
                  watch_data->player_data->art_url);
        print_player_list(*watch_data->pulse->players, TRUE);
        if (watch_data->player_data) {
          watch_data->player_data->art_url_watch_id = 0;
        }
      }
      g_free(filename);
    }

    ptr += sizeof(struct inotify_event) + event->len;
  }

  g_free(watch_data);
  return G_SOURCE_REMOVE;
}

void setup_art_url_inotify(PlayerData *data, PulseData *pulse) {
  if (!data || !data->art_url) {
    return;
  }

  cleanup_art_url_watch(data);

  int inotify_fd = inotify_init1(IN_NONBLOCK);
  if (inotify_fd < 0) {
    DEBUG_MSG("ERROR: inotify_init failed");
    return;
  }

  const gchar *runtime = g_get_user_runtime_dir();
  if (!runtime || *runtime == '\0') {
    runtime = "/run/user/1000";
  }
  gchar *watch_dir = g_build_filename(runtime, "album_art_cache", NULL);
  int wd_watch =
      inotify_add_watch(inotify_fd, watch_dir, IN_CLOSE_WRITE | IN_ONESHOT);
  g_free(watch_dir);

  if (wd_watch < 0) {
    DEBUG_MSG("ERROR: inotify add dirextory watch failed");
    close(inotify_fd);
    return;
  }

  DEBUG_MSG("INFO:  Inotify waiting event on: %s", safe_str(data->art_url));

  ArtUrlWatchData *watch_data = g_new0(ArtUrlWatchData, 1);
  watch_data->player_data = data;
  watch_data->pulse = pulse;

  GIOChannel *channel = g_io_channel_unix_new(inotify_fd);
  g_io_channel_set_encoding(channel, NULL, NULL);
  g_io_channel_set_close_on_unref(channel, TRUE);

  data->art_url_watch_id =
      g_io_add_watch(channel, G_IO_IN, on_art_file_created, watch_data);

  g_io_channel_unref(channel);
}

// Convert seconds to HMS (MM:SS or H:MM:SS), or "live" for specified max
void to_hms(int64_t s, int64_t position, char *hms, size_t hms_size) {
  /* HTML video players treat "live" playback a few ways:
   * 0 is "live" position unchanging and -n is a decrementing duration;
   * position & duration increment together "live" if position == duration;
   * We include >= duration because position is handled independent from the
   * browser.Which results in over increments as duration isn't a subscribed
   * event meaning the position will increment but duration will be static.
   * This could be changed but would result unnecessary gtk redraws with no
   * visible UI changes.
   * 50390 is an abitrary length youtube uses for many live broadcasts
   * */
  if (s == 0) {
    snprintf(hms, hms_size, "0:00");
    return;
  }
  if (s < 0 || (s > 0 && position >= s) || s == INT64_MAX || s == 50390) {
    snprintf(hms, hms_size, "live");
    return;
  }
  long hours = s / 3600;
  long minutes = (s / 60) % 60;
  long seconds = s % 60;
  if (hours > 0) {
    snprintf(hms, hms_size, "%ld:%02ld:%02ld", hours, minutes, seconds);
  } else {
    snprintf(hms, hms_size, "%ld:%02ld", minutes, seconds);
  }
}

static void match_player(PulseData *pulse, const char *key,
                         PlayerData **out_player) {
  if (!key || !out_player) {
    return;
  }
  *out_player = NULL;

  for (GList *iter = *pulse->players; iter; iter = iter->next) {
    PlayerData *player = iter->data;
    if ((player && player->name &&
         g_ascii_strcasecmp(key, player->name) == 0) ||
        (player && player->instance &&
         g_ascii_strcasecmp(key, player->instance) == 0)) {
      *out_player = player;
      DEBUG_MSG("INFO:  Matched player '%s'", key);
      return;
    }
  }
  DEBUG_MSG("INFO:  Failed to match '%s' with any player.", key);
  return;
}

static PlayerData *find_player_by_pid(GList *players, pid_t target) {
  for (GList *iter = players; iter; iter = iter->next) {
    PlayerData *p = iter->data;
    if (p && p->busPID && target == p->busPID) {
      return p;
    }
  }
  return NULL;
}

static void match_pid(PulseData *pulse, const pid_t pid,
                      PlayerData **out_player) {
  if (!pid || !out_player) {
    return;
  }
  *out_player = NULL;

  *out_player = find_player_by_pid(*pulse->players, pid);
  if (*out_player) {
    DEBUG_MSG("INFO:  Matched player PID '%u'", pid);
    return;
  }

  /* chrome PPID check */
  char path[64];
  snprintf(path, sizeof(path), "/proc/%d/stat", pid);
  FILE *f = fopen(path, "r");
  pid_t ppid = -1;
  if (f) {
    fscanf(f, "%*d (%*[^)]) %*c %d", &ppid);
    fclose(f);
  }

  if (ppid > 0) {
    *out_player = find_player_by_pid(*pulse->players, ppid);
    if (*out_player) {
      DEBUG_MSG("INFO:  Matched player PPID '%u'", ppid);
      return;
    }
  }

  DEBUG_MSG("INFO:  Failed to match '%u' with any PID.", pid);
}

/* PulseAudio sink input info callback */
static void sink_input_info_cb(pa_context *c, const pa_sink_input_info *i,
                               int eol, void *userdata) {
  (void)c; // suppress unused paramater warning
  PulseData *pulse = userdata;
  if (eol || !i || !pulse) {
    return;
  }

  if (i->corked) {
    return;
  }

  const char *binary_name =
      pa_proplist_gets(i->proplist, "application.process.binary");
  const char *fallback_name = pa_proplist_gets(i->proplist, "application.name");
  const char *media_name = pa_proplist_gets(i->proplist, "media.name");
  pid_t pid = 0;
  const char *str = pa_proplist_gets(i->proplist, "application.process.id");
  if (str) {
    char *end;
    long val = strtol(str, &end, 10);
    pid = (pid_t)(*end == '\0' && val > 0 ? val : 0);
  }

  if (!binary_name) {
    if (!fallback_name) {
      if (g_ascii_strcasecmp(media_name, "audio_src")) {
        binary_name = "spotify";
      } else {
        DEBUG_MSG(
            "INFO:  Skipping sink input with no binary_name or fallback_name: "
            "index=%u",
            i->index);
        return;
      }
    } else {
      DEBUG_MSG("INFO:  No binary name Attempting fallback.");
      binary_name = fallback_name;
      DEBUG_MSG("INFO:  fallback success: %s", safe_str(binary_name));
    }
  }

  DEBUG_MSG(
      "INFO:  PulseAudio index %u sink info: binary_name=%s, fallback_name=%s, "
      "application_ID=%u",
      i->index, safe_str(binary_name), safe_str(fallback_name), pid);

  /* Find matching player */
  PlayerData *matched_player = NULL;

  /* Browser remap table */
  if (g_ascii_strcasecmp(binary_name, "chrome") == 0 ||
      g_ascii_strcasecmp(binary_name, "opera") == 0) {
    binary_name = "chromium";
  } else if (g_ascii_strcasecmp(binary_name, "librewolf") == 0 ||
             g_ascii_strcasecmp(binary_name, "zen-bin") == 0 ||
             g_ascii_strcasecmp(binary_name, "mullvadbrowser.real") == 0) {
    binary_name = "firefox";
  } else if (g_ascii_strcasecmp(binary_name, "msedge") == 0) {
    binary_name = "edge";
  }

  if (pid) {
    DEBUG_MSG("INFO:  Attempting player match for PID: %u", pid);
    match_pid(pulse, pid, &matched_player);
  }

  if (!matched_player) {
    DEBUG_MSG("INFO:  Attempting player match for name: %s", binary_name);
    match_player(pulse, binary_name, &matched_player);
  }

  if (!matched_player) {
    /* Create default PlayerData for unrecognized sink input */
    DEBUG_MSG("INFO:  Non-Player Pulseaudio Sink: %d", i->index);
    PlayerData *default_player = g_new0(PlayerData, 1);
    default_player->name = g_strdup(binary_name ? binary_name : "Unknown");
    default_player->display_name = g_strdup(fallback_name);
    default_player->media_name = g_strdup(media_name);
    default_player->index = i->index;
    default_player->sink = i->sink;
    default_player->volume = pa_volume_to_percent(&i->volume);
    default_player->mute = i->mute;

    *pulse->players = g_list_append(*pulse->players, default_player);
  } else {
    /* Update existing player with sink input info */
    g_free(matched_player->display_name);
    g_free(matched_player->media_name);
    matched_player->display_name = g_strdup(fallback_name);
    matched_player->media_name = g_strdup(media_name);
    matched_player->index = i->index;
    matched_player->sink = i->sink;
    matched_player->volume = pa_volume_to_percent(&i->volume);
    matched_player->mute = i->mute;
  }

  print_player_list(*pulse->players, FALSE);
}

static void remove_sink_input(PlayerData *player, PulseData *pulse) {
  if (!player) {
    return;
  }

  if (!player->instance) {
    GList *link = g_list_find(*pulse->players, player);
    if (link) {
      *pulse->players = g_list_delete_link(*pulse->players, link);
      DEBUG_MSG("INFO:  Sink-input removed: %s (index: %d)", player->name,
                player->index);
      player_data_free(player);
      print_player_list(*pulse->players, FALSE);
      return;
    }
  }

  player->index = 0;
  player->sink = 0;
  player->volume = 0;
  player->mute = FALSE;

  print_player_list(*pulse->players, FALSE);
}

static void subscribe_cb(pa_context *c, pa_subscription_event_type_t t,
                         guint32 idx, void *userdata) {
  PulseData *pulse = userdata;
  pa_subscription_event_type_t facility =
      t & PA_SUBSCRIPTION_EVENT_FACILITY_MASK;
  pa_subscription_event_type_t type = t & PA_SUBSCRIPTION_EVENT_TYPE_MASK;

  if (facility != PA_SUBSCRIPTION_EVENT_SINK_INPUT) {
    return;
  }
  if (type != PA_SUBSCRIPTION_EVENT_NEW &&
      type != PA_SUBSCRIPTION_EVENT_CHANGE &&
      type != PA_SUBSCRIPTION_EVENT_REMOVE) {
    return;
  }

  if (type == PA_SUBSCRIPTION_EVENT_REMOVE) {
    for (GList *l = *pulse->players; l; l = l->next) {
      PlayerData *p = l->data;
      if (p->index == idx) {
        DEBUG_MSG("INFO:  Received sink-input removal for %s (index: %i)",
                  p->name, p->index);
        remove_sink_input(p, pulse);
        break;
      }
    }
    return;
  }

  pa_operation *op =
      pa_context_get_sink_input_info(c, idx, sink_input_info_cb, pulse);
  if (op) {
    pa_operation_unref(op);
  }
}

/* PulseAudio context state callback */
static void context_state_cb(pa_context *c, void *userdata) {
  PulseData *pulse = userdata;
  pa_context_state_t state = pa_context_get_state(c);
  switch (state) {
  case PA_CONTEXT_READY:
    DEBUG_MSG("INFO:  PulseAudio context Ready");
    pa_context_set_subscribe_callback(c, subscribe_cb, pulse);
    {
      pa_operation *op_sub = pa_context_subscribe(
          c, PA_SUBSCRIPTION_MASK_SINK | PA_SUBSCRIPTION_MASK_SINK_INPUT, NULL,
          NULL);
      if (op_sub) {
        pa_operation_unref(op_sub);
      }
    }
    {
      pa_operation *op_input =
          pa_context_get_sink_input_info_list(c, sink_input_info_cb, pulse);
      if (op_input) {
        pa_operation_unref(op_input);
      }
    }
    break;
  case PA_CONTEXT_FAILED:
  case PA_CONTEXT_TERMINATED:
    DEBUG_MSG("ERROR: PulseAudio context failed or terminated: %s",
              pa_strerror(pa_context_errno(c)));
    break;
  case PA_CONTEXT_CONNECTING:
    DEBUG_MSG("INFO:  PulseAudio Connecting");
    break;
  case PA_CONTEXT_AUTHORIZING:
    DEBUG_MSG("INFO:  PulseAudio Authorizing");
    break;
  case PA_CONTEXT_SETTING_NAME:
    DEBUG_MSG("INFO:  PulseAudio Setting Name");
    break;
  default:
    DEBUG_MSG("WARN: Unknown PulseAudio context state: %d", state);
    break;
  }
}

static gsize find_image_offset(const guchar *data, gsize len) {
  if (!data || len == 0) {
    return 0;
  }

  /* Quick checks for the very common headers at 0 */
  if (len >= 8 &&
      data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G' &&
      data[4] == 0x0D && data[5] == 0x0A && data[6] == 0x1A && data[7] == 0x0A) {
    return 0;
  }
  if (len >= 3 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF) {
    return 0;
  }
  if (len >= 12 &&
      data[0] == 'R' && data[1] == 'I' && data[2] == 'F' && data[3] == 'F' &&
      data[8] == 'W' && data[9] == 'E' && data[10] == 'B' && data[11] == 'P') {
    return 0;
  }
  if (len >= 6 && (memcmp(data, "GIF89a", 6) == 0 || memcmp(data, "GIF87a", 6) == 0)) {
    return 0;
  }
  if (len >= 2 && data[0] == 'B' && data[1] == 'M') {
    return 0;
  }
  if (len >= 4 && ((data[0] == 'I' && data[1] == 'I' && data[2] == 0x2A && data[3] == 0x00) ||
                    (data[0] == 'M' && data[1] == 'M' && data[2] == 0x00 && data[3] == 0x2A))) {
    return 0; /* TIFF */
  }
  /* Text-based SVG: typical start is '<' optionally preceded by UTF BOM */
  for (gsize i = 0; i < len && i < 4; i++) { /* check small leading BOM variants */
    if (len >= i + 4 && data[i] == '<' && (data[i+1] == '?' || data[i+1] == 's' || data[i+1] == 'S')) {
      return 0;
    }
  }

  /* If not at 0, scan for known signatures elsewhere within a reasonable window.
     Limit scanning to first e.g. 64 KiB to avoid pathological costs. */
  gsize scan_limit = len < 65536 ? len : 65536;
  for (gsize i = 0; i + 12 <= scan_limit; i++) {
    /* PNG */
    if (data[i] == 0x89 && data[i+1] == 'P' && data[i+2] == 'N' && data[i+3] == 'G' &&
        data[i+4] == 0x0D && data[i+5] == 0x0A && data[i+6] == 0x1A && data[i+7] == 0x0A) {
      return i;
    }
    /* JPEG */
    if (data[i] == 0xFF && data[i+1] == 0xD8 && data[i+2] == 0xFF) {
      return i;
    }
    /* WebP */
    if (data[i] == 'R' && data[i+1] == 'I' && data[i+2] == 'F' && data[i+3] == 'F' &&
        data[i+8] == 'W' && data[i+9] == 'E' && data[i+10] == 'B' && data[i+11] == 'P') {
      return i;
    }
    /* GIF */
    if (i + 6 <= scan_limit && (memcmp(data + i, "GIF89a", 6) == 0 || memcmp(data + i, "GIF87a", 6) == 0)) {
      return i;
    }
    /* BMP */
    if (data[i] == 'B' && data[i+1] == 'M') {
      return i;
    }
    /* TIFF */
    if ((data[i] == 'I' && data[i+1] == 'I' && data[i+2] == 0x2A && data[i+3] == 0x00) ||
        (data[i] == 'M' && data[i+1] == 'M' && data[i+2] == 0x00 && data[i+3] == 0x2A)) {
      return i;
    }
    /* basic SVG detection: angle bracket followed by possible '!' or '?' or 's' */
    if (data[i] == '<' && (i + 4 <= scan_limit) &&
        (data[i+1] == '?' || data[i+1] == '!' || data[i+1] == 's' || data[i+1] == 'S')) {
      return i;
    }
  }

  return 0;
}

gboolean base64_art_to_file(const gchar *filename, const gchar *base64) {
  if (!filename || !base64 || !*base64) {
    return FALSE;
  }

  const gchar *payload = base64;
  gchar *mime = NULL;

  if (g_str_has_prefix(base64, "data:")) {
    const gchar *comma = strchr(base64, ',');
    if (comma) {
      const gchar *meta_start = base64 + 5;
      const gchar *meta_end = comma;
      gsize mlen = meta_end - meta_start;
      mime = g_strndup(meta_start, mlen);

      payload = comma + 1;
    }
  } else {
    payload = base64;
  }

  /* Decode base64 */
  gsize bin_len = 0;
  guchar *bin = g_base64_decode(payload, &bin_len);
  if (!bin || bin_len == 0) {
    g_free(bin);
    g_free(mime);
    return FALSE;
  }

  gboolean wrote = FALSE;
  gsize offset = 0;

  /* Helper: check header matches mime */
  gboolean header_matches_mime = FALSE;
  if (mime && g_str_has_prefix(mime, "image/")) {
    if (g_str_has_prefix(mime + 6, "png")) {
      if (bin_len >= 8 && memcmp(bin, "\x89PNG\x0D\x0A\x1A\x0A", 8) == 0) {
        header_matches_mime = TRUE;
      }
    } else if (g_str_has_prefix(mime + 6, "jpeg") || g_str_has_prefix(mime + 6, "jpg")) {
      if (bin_len >= 3 && bin[0] == 0xFF && bin[1] == 0xD8 && bin[2] == 0xFF) {
        header_matches_mime = TRUE;
      }
    } else if (g_str_has_prefix(mime + 6, "webp")) {
      if (bin_len >= 12 && memcmp(bin, "RIFF", 4) == 0 && memcmp(bin + 8, "WEBP", 4) == 0) {
        header_matches_mime = TRUE;
      }
    } else if (g_str_has_prefix(mime + 6, "gif")) {
      if (bin_len >= 6 && (memcmp(bin, "GIF89a", 6) == 0 || memcmp(bin, "GIF87a", 6) == 0)) {
        header_matches_mime = TRUE;
      }
    } else if (g_str_has_prefix(mime + 6, "svg") || g_str_has_prefix(mime + 6, "svg+xml")) {
      for (gsize i = 0; i < bin_len && i < 64; i++) {
        if (bin[i] == '<') {
          header_matches_mime = TRUE; break;
        }
        if (bin[i] > 0x7F) {
          break;
        }
      }
    } else {
      header_matches_mime = FALSE;
    }
  }

  if (header_matches_mime) {
    offset = 0;
  } else {
    gsize found = find_image_offset(bin, bin_len);
    if (found > 0) {
      offset = found;
    } else {
      offset = 0;
    }
  }

  gchar *dir = g_path_get_dirname(filename);
  g_mkdir_with_parents(dir, 0755);
  g_free(dir);

  FILE *fp = fopen(filename, "wb");
  if (fp) {
    size_t written = fwrite(bin + offset, 1, bin_len - offset, fp);
    fclose(fp);
    if (written == (size_t)(bin_len - offset)) {
      wrote = TRUE;
    }
  }

  g_free(bin);
  g_free(mime);

  return wrote;
}

char *get_firefoxmpris_png(void)
{
    const char *home = getenv("HOME");
    if (!home) {
        errno = ENOENT;
        return NULL;
    }

    char dirpath[PATH_MAX];
    if (snprintf(dirpath, sizeof(dirpath),
                 "%s/.config/librewolf/librewolf/firefox-mpris",
                 home) >= (int)sizeof(dirpath)) {
        errno = ENAMETOOLONG;
        return NULL;
    }

    DIR *dir = opendir(dirpath);
    if (!dir)
        return NULL;                /* errno already set by opendir */

    char *result = NULL;
    struct dirent *ent;

    while ((ent = readdir(dir)) != NULL) {
        const char *name = ent->d_name;
        size_t len = strlen(name);

        /* skip . and .. */
        if (name[0] == '.' && (name[1] == '\0' ||
                              (name[1] == '.' && name[2] == '\0')))
            continue;

        /* check for .png extension (case-sensitive) */
        if (len < 5 || strcmp(name + len - 4, ".png") != 0)
            continue;

        /* already found one → more than one PNG */
        if (result) {
            free(result);
            result = NULL;
            errno = EEXIST;         /* or any other code you prefer */
            break;
        }

        /* build absolute path */
        size_t needed = strlen(dirpath) + 1 + len + 1;
        result = malloc(needed);
        if (!result) {
            /* malloc sets errno */
            break;
        }
        snprintf(result, needed, "%s/%s", dirpath, name);
    }

    closedir(dir);

    /* if we never found a PNG, make sure errno reflects that */
    if (!result && errno != EEXIST && errno != ENOMEM)
        errno = ENOENT;

    return result;
}

/* Helper function to update metadata and properties */
static void update_metadata(PlayerData *data, PulseData *pulse) {
  if (!data) {
    return;
  }

  /* Free existing metadata */
  g_free(data->title);
  g_free(data->album);
  g_free(data->artist);
  g_free(data->art_url);
  data->title = data->album = data->artist = data->art_url = NULL;

  cleanup_art_url_watch(data);

  if (!data->player) {
    DEBUG_MSG("INFO:  No player for %s", safe_str(data->name));
    return;
  }

  g_object_get(data->player, "can-control", &data->can_control, "can-go-next",
               &data->can_go_next, "can-go-previous", &data->can_go_previous,
               "can-pause", &data->can_pause, "can-play", &data->can_play,
               "can-seek", &data->can_seek, "playback-status",
               &data->playback_status, NULL);

  GError *error = NULL;

  data->title = playerctl_player_get_title(data->player, &error);
  if (error) {
    DEBUG_MSG("ERROR: Failed to get title for %s: %s", safe_str(data->name),
              error->message);
    g_error_free(error);
    error = NULL;
  }

  data->album = playerctl_player_get_album(data->player, &error);
  if (error) {
    DEBUG_MSG("ERROR: Failed to get album for %s: %s", safe_str(data->name),
              error->message);
    g_error_free(error);
    error = NULL;
  }

  data->artist = playerctl_player_get_artist(data->player, &error);
  if (error) {
    DEBUG_MSG("ERROR: Failed to get artist for %s: %s", safe_str(data->name),
              error->message);
    g_error_free(error);
    error = NULL;
  }

  /* Art URL */
  gchar *raw_art_url = playerctl_player_print_metadata_prop(
      data->player, "mpris:artUrl", &error);
  if (error) {
    DEBUG_MSG("ERROR: Failed to get artUrl for %s: %s", safe_str(data->name),
              error->message);
    g_error_free(error);
    error = NULL;
  } else if (raw_art_url) {
    if (g_str_has_prefix(raw_art_url, "data:image/")) {
      const gchar *runtime = g_get_user_runtime_dir();
      gchar *path = g_strconcat(runtime, "/album_art_cache/", data->instance, NULL);

      if (base64_art_to_file(path, raw_art_url)) {
        data->art_url = path;
      } else {
        data->art_url = g_strdup(raw_art_url);
        g_free(path);
      }
    } else if (g_str_has_prefix(raw_art_url, "https://i.scdn.co/image/")) {
      const gchar *runtime = g_get_user_runtime_dir();
      data->art_url = g_strconcat(runtime, "/album_art_cache/", raw_art_url + 23, NULL);
    } else if (g_str_has_prefix(raw_art_url, "file:///")) {
      data->art_url = g_strdup(raw_art_url + 7);
    } else {
      data->art_url = g_strdup(raw_art_url);
    }
    g_free(raw_art_url);
    raw_art_url = NULL;

    if (data->art_url && strlen(data->art_url) > 0 &&
        !g_str_has_prefix(data->art_url, "data:image/") &&
        !g_file_test(data->art_url, G_FILE_TEST_EXISTS)) {
      setup_art_url_inotify(data, pulse);
    }
  /* arturl empty firefox bug patch attempt */
  } else if (g_str_has_prefix(data->instance, "firefox")) {
    data->art_url = get_firefoxmpris_png();
  }

  /* Length */
  gchar *length_str = playerctl_player_print_metadata_prop(
      data->player, "mpris:length", &error);
  if (error) {
    DEBUG_MSG("ERROR: Failed to get length for %s: %s", safe_str(data->name),
              error->message);
    g_error_free(error);
    error = NULL;
  } else if (length_str) {
    char *endptr = NULL;
    /* microseconds to ceiling second */
    gint64 len = strtoll(length_str, &endptr, 10);
    data->length =
        len <= INT64_MAX - 999999 ? (len + 999999) / 1000000 : INT64_MAX;
    if (endptr == length_str || *endptr != '\0') {
      DEBUG_MSG("ERROR: Failed to parse length for %s: %s",
                safe_str(data->name), length_str);
      data->length = 0;
    }
    g_free(length_str);
    length_str = NULL;
  }

  /* Position (unfollowed we only use this for flagging LIVE) */
  data->position = playerctl_player_get_position(data->player, &error);
  if (error) {
    DEBUG_MSG("ERROR: Failed to get position for %s: %s", safe_str(data->name),
              error->message);
    g_error_free(error);
    error = NULL;
    data->position = 0;
  } else {
    /* microseconds to ceiling second */
    data->position = ((data->position + 999999) / 1000000);
  }

  /* PulseAudio update */
  if (pulse && pulse->context &&
      pa_context_get_state(pulse->context) == PA_CONTEXT_READY) {
    pa_operation *op = pa_context_get_sink_input_info_list(
        pulse->context, sink_input_info_cb, pulse);
    if (op) {
      pa_operation_unref(op);
    }
  }

  DEBUG_MSG("INFO:  Updated metadata for %s", safe_str(data->instance));
}

static gboolean print_callback(gpointer user_data) {
  gchar *json_str = (gchar *)user_data;
  DEBUG_MSG("StdOut:");
  g_print("%s\n", json_str);
  DEBUG_MSG("------");
  g_free(last_json_output);
  last_json_output = g_strdup(json_str);
  g_free(json_str);
  debounce_timeout_id = 0;
  return FALSE;
}
/* Helper function to print the list of players as JSON */
static void print_player_list(GList *players, gboolean force_output) {
  JsonBuilder *builder = json_builder_new();
  json_builder_begin_array(builder);

  for (GList *iter = players; iter != NULL; iter = iter->next) {
    PlayerData *data = iter->data;
    json_builder_begin_object(builder);

    json_builder_set_member_name(builder, "instance");
    json_builder_add_string_value(builder, data->instance);

    json_builder_set_member_name(builder, "name");
    json_builder_add_string_value(
        builder, data->display_name ? data->display_name : data->name);

    json_builder_set_member_name(builder, "mediaName");
    json_builder_add_string_value(builder, data->media_name ? data->media_name
                                                            : data->name);

    json_builder_set_member_name(builder, "canQuit");
    json_builder_add_boolean_value(builder, data->can_quit);

    json_builder_set_member_name(builder, "canControl");
    json_builder_add_boolean_value(builder, data->can_control);

    json_builder_set_member_name(builder, "canGoNext");
    json_builder_add_boolean_value(builder, data->can_go_next);

    json_builder_set_member_name(builder, "canGoPrevious");
    json_builder_add_boolean_value(builder, data->can_go_previous);

    json_builder_set_member_name(builder, "canPause");
    json_builder_add_boolean_value(builder, data->can_pause);

    json_builder_set_member_name(builder, "canPlay");
    json_builder_add_boolean_value(builder, data->can_play);

    json_builder_set_member_name(builder, "canSeek");
    json_builder_add_boolean_value(builder, data->can_seek);

    json_builder_set_member_name(builder, "playbackStatus");
    json_builder_add_int_value(builder, data->playback_status);

    json_builder_set_member_name(builder, "title");
    json_builder_add_string_value(builder, data->title ? data->title : "");

    json_builder_set_member_name(builder, "album");
    json_builder_add_string_value(builder, data->album ? data->album : "");

    json_builder_set_member_name(builder, "artist");
    json_builder_add_string_value(builder, data->artist ? data->artist : "");

    json_builder_set_member_name(builder, "artUrl");
    json_builder_add_string_value(builder, data->art_url ? data->art_url : "");

    json_builder_set_member_name(builder, "position");
    json_builder_add_int_value(builder, data->position);

    json_builder_set_member_name(builder, "length");
    json_builder_add_int_value(builder, data->length);

    json_builder_set_member_name(builder, "lengthHMS");
    char hms[32] = "";
    to_hms(data->length, data->position, hms, sizeof(hms));
    json_builder_add_string_value(builder, hms);

    json_builder_set_member_name(builder, "shuffle");
    json_builder_add_int_value(builder, data->shuffle);

    json_builder_set_member_name(builder, "loop");
    json_builder_add_int_value(builder, data->loop_status);

    json_builder_set_member_name(builder, "index");
    json_builder_add_int_value(builder, data->index);

    json_builder_set_member_name(builder, "sinkId");
    json_builder_add_int_value(builder, data->sink);

    json_builder_set_member_name(builder, "volume");
    json_builder_add_int_value(builder, data->volume);

    json_builder_set_member_name(builder, "isMute");
    json_builder_add_boolean_value(builder, data->mute);

    json_builder_end_object(builder);
  }

  json_builder_end_array(builder);

  JsonNode *root = json_builder_get_root(builder);
  JsonGenerator *generator = json_generator_new();
  json_generator_set_root(generator, root);
  json_generator_set_pretty(generator, FALSE);
  gchar *json_str = json_generator_to_data(generator, NULL);

  /* should print? */
  if (!(force_output || last_json_output == NULL ||
        strcmp(json_str, last_json_output) != 0)) {
    g_free(json_str);
    json_node_free(root);
    g_object_unref(generator);
    g_object_unref(builder);
    return;
  }

  /* Debounce outputs */
  if (debounce_timeout_id != 0) {
    g_source_remove(debounce_timeout_id);
    debounce_timeout_id = 0;
  }

  if (force_output) {
    DEBUG_MSG("StdOut: Forced");
    g_print("%s\n", json_str);
    DEBUG_MSG("------");
    g_free(last_json_output);
    last_json_output = g_strdup(json_str);
  } else {
    debounce_timeout_id = g_timeout_add(50, print_callback, g_strdup(json_str));
  }

  g_free(json_str);
  json_node_free(root);
  g_object_unref(generator);
  g_object_unref(builder);
}

static PlayerData *find_player_data(PulseData *pulse, PlayerctlPlayer *player) {
  if (!pulse) {
    return NULL;
  }
  for (GList *iter = *pulse->players; iter != NULL; iter = iter->next) {
    PlayerData *d = iter->data;
    if (d && d->player == player) {
      return d;
    }
  }
  return NULL;
}

/* Callback for the playback-status signal */
static void on_playback_status(PlayerctlPlayer *player,
                               PlayerctlPlaybackStatus status,
                               gpointer user_data) {
  PulseData *pulse = user_data;
  PlayerData *data = find_player_data(pulse, player);
  if (data) {
    data->playback_status = status;
    DEBUG_MSG("Updating playback status for %s", safe_str(data->name));
    print_player_list(*pulse->players, FALSE);
  }
}

/* Callback for the metadata signal */
static void on_metadata(PlayerctlPlayer *player, GVariant *metadata,
                        gpointer user_data) {
  (void)metadata; // suppress unused paramater warning
  PulseData *pulse = user_data;
  PlayerData *data = find_player_data(pulse, player);
  if (data) {
    update_metadata(data, pulse);
    DEBUG_MSG("Updating Metadata for %s", safe_str(data->name));
    print_player_list(*pulse->players, FALSE);
  }
}

/* Callback for the shuffle signal */
static void on_shuffle(PlayerctlPlayer *player, gboolean shuffle,
                       gpointer user_data) {
  PulseData *pulse = user_data;
  PlayerData *data = find_player_data(pulse, player);
  if (data) {
    data->shuffle = shuffle;
    DEBUG_MSG("Updating shuffle status for %s: %d", safe_str(data->name),
              shuffle);
    print_player_list(*pulse->players, FALSE);
  }
}

/* Callback for the loop-status signal */
static void on_loop_status(PlayerctlPlayer *player, PlayerctlLoopStatus status,
                           gpointer user_data) {
  PulseData *pulse = user_data;
  PlayerData *data = find_player_data(pulse, player);
  if (data) {
    data->loop_status = status;
    DEBUG_MSG("Updating loop status for %s: %d", safe_str(data->name), status);
    print_player_list(*pulse->players, FALSE);
  }
}

static int check_property_exists(const char *instance, const char *property) {
  static const char *interface = "org.mpris.MediaPlayer2.Player";

  char dest[256];
  snprintf(dest, sizeof(dest), "org.mpris.MediaPlayer2.%s", instance);

  DBusConnection *conn = dbus_bus_get(DBUS_BUS_SESSION, NULL);
  int result = EXIT_FAILURE;
  DBusMessage *msg =
      dbus_message_new_method_call(dest, "/org/mpris/MediaPlayer2",
                                   "org.freedesktop.DBus.Properties", "Get");
  dbus_message_append_args(msg, DBUS_TYPE_STRING, &interface, DBUS_TYPE_STRING,
                           &property, DBUS_TYPE_INVALID);

  DBusMessage *reply =
      dbus_connection_send_with_reply_and_block(conn, msg, -1, NULL);
  dbus_message_unref(msg);

  if (reply) {
    result = EXIT_SUCCESS;
    dbus_message_unref(reply);
  }
  dbus_connection_unref(conn);
  return result;
}

dbus_bool_t get_can_quit(const char *interface) {
  static const char *interface_str = "org.mpris.MediaPlayer2";
  static const char *property_str = "CanQuit";

  char dest[256];
  snprintf(dest, sizeof(dest), "org.mpris.MediaPlayer2.%s", interface);

  DBusConnection *conn = dbus_bus_get(DBUS_BUS_SESSION, NULL);
  DBusMessage *msg =
      dbus_message_new_method_call(dest, "/org/mpris/MediaPlayer2",
                                   "org.freedesktop.DBus.Properties", "Get");
  dbus_message_append_args(msg, DBUS_TYPE_STRING, &interface_str,
                           DBUS_TYPE_STRING, &property_str, DBUS_TYPE_INVALID);

  DBusMessage *reply =
      dbus_connection_send_with_reply_and_block(conn, msg, -1, NULL);
  dbus_message_unref(msg);

  dbus_bool_t value = FALSE;
  if (reply) {
    DBusMessageIter iter, sub;
    dbus_message_iter_init(reply, &iter);
    dbus_message_iter_recurse(&iter, &sub);
    dbus_message_iter_get_basic(&sub, &value);
    dbus_message_unref(reply);
  }
  dbus_connection_unref(conn);
  return value;
}

static pid_t get_pid_for_bus_name(const char *interface) {
  GError *error = NULL;
  GDBusConnection *conn = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
  if (!conn) {
    g_printerr("Failed to connect to session bus: %s\n",
               error ? error->message : "unknown");
    g_clear_error(&error);
    return -1;
  }

  char dest[256];
  snprintf(dest, sizeof(dest), "org.mpris.MediaPlayer2.%s", interface);

  GVariant *res = g_dbus_connection_call_sync(
      conn, "org.freedesktop.DBus", "/org/freedesktop/DBus",
      "org.freedesktop.DBus", "GetConnectionUnixProcessID",
      g_variant_new("(s)", dest), G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE,
      -1, NULL, &error);

  if (!res) {
    g_printerr("GetConnectionUnixProcessID failed: %s\n",
               error ? error->message : "unknown");
    g_clear_error(&error);
    g_object_unref(conn);
    return -1;
  }

  guint pid_u = 0;
  g_variant_get(res, "(u)", &pid_u);
  g_variant_unref(res);
  g_object_unref(conn);

  return (pid_t)pid_u;
}

/* Helper function to create PlayerData from PlayerctlPlayerName */
static PlayerData *player_data_new(PlayerctlPlayerName *name, PulseData *pulse,
                                   gboolean *is_new) {
  if (!name || !is_new) {
    return NULL;
  }
  *is_new = TRUE;
  PlayerData *existing = NULL;
  for (GList *iter = *pulse->players; iter; iter = iter->next) {
    PlayerData *d = iter->data;
    if (g_ascii_strcasecmp(d->instance, name->instance) == 0) {
      existing = d;
      break;
    }
  }
  PlayerData *data;
  if (existing) {
    data = existing;
    *is_new = FALSE;
    g_free(data->instance);
    data->instance = g_strdup(name->instance ? name->instance : "");
    data->can_quit = get_can_quit(data->instance);
    data->source = name->source;
    data->busPID = get_pid_for_bus_name(data->instance);
  } else {
    data = g_new0(PlayerData, 1);
    data->name = g_strdup(name->name ? name->name : "Unknown");
    data->instance = g_strdup(name->instance ? name->instance : "");
    data->can_quit = get_can_quit(data->instance);
    data->source = name->source;
    data->busPID = get_pid_for_bus_name(data->instance);
    DEBUG_MSG("INFO:  New PlayerData with BusPID: %u", data->busPID);
  }
  GError *error = NULL;
  data->player = playerctl_player_new_from_name(name, &error);
  if (error) {
    DEBUG_MSG("Failed to create player for %s: %s", safe_str(name->name),
              error->message);
    g_error_free(error);
  }
  if (data->player) {
    // if (check_can_shuffle(data) == 0) {
    if (check_property_exists(data->instance, "Shuffle") == 0) {
      g_signal_connect(data->player, "shuffle", G_CALLBACK(on_shuffle), pulse);
      g_object_get(data->player, "shuffle", &data->shuffle, NULL);
    } else {
      data->shuffle = -1;
    }
    // if (check_can_loop(data) == 0 ) {
    if (check_property_exists(data->instance, "LoopStatus") == 0) {
      g_signal_connect(data->player, "loop-status", G_CALLBACK(on_loop_status),
                       pulse);
      g_object_get(data->player, "loop-status", &data->loop_status, NULL);
    } else {
      data->loop_status = -1;
    }
    g_signal_connect(data->player, "playback-status",
                     G_CALLBACK(on_playback_status), pulse);
    g_signal_connect(data->player, "metadata", G_CALLBACK(on_metadata), pulse);
    update_metadata(data, pulse);
  }
  DEBUG_MSG("INFO:  Created/Updated PlayerData for %s (instance: %s)",
            safe_str(data->name), safe_str(data->instance));
  return data;
}

/* Helper function to free PlayerData */
static void player_data_free(gpointer data) {
  PlayerData *player_data = data;
  if (!player_data) {
    return;
  }

  cleanup_art_url_watch(player_data);

  if (player_data->player) {
    g_object_unref(player_data->player);
    player_data->player = NULL;
  }
  g_free(player_data->name);
  g_free(player_data->display_name);
  g_free(player_data->media_name);
  g_free(player_data->instance);
  g_free(player_data->title);
  g_free(player_data->album);
  g_free(player_data->artist);
  g_free(player_data->art_url);
  g_free(player_data);
}

/* Helper function to find a player by instance */
static GList *find_player_by_instance(GList *players, const gchar *instance) {
  if (!instance) {
    return NULL;
  }
  for (GList *iter = players; iter != NULL; iter = iter->next) {
    PlayerData *data = iter->data;
    if (data && data->instance && strcmp(data->instance, instance) == 0) {
      return iter;
    }
  }
  return NULL;
}

/* Callback for the name-appeared signal */
static void on_name_appeared(PlayerctlPlayerManager *manager,
                             PlayerctlPlayerName *name, gpointer user_data) {
  (void)manager;
  PulseData *pulse = user_data;
  if (!pulse || !name) {
    return;
  }
  DEBUG_MSG("INFO:  Received name-appeared for %s (instance: %s)",
            safe_str(name->name), safe_str(name->instance));
  if (find_player_by_instance(*pulse->players, name->instance) == NULL) {
    gboolean is_new;
    PlayerData *data = player_data_new(name, pulse, &is_new);
    if (data && is_new) {
      *pulse->players = g_list_append(*pulse->players, data);
    }
    print_player_list(*pulse->players, FALSE);
  } else {
    DEBUG_MSG("ERROR: Player %s (instance: %s) already exists, skipping",
              safe_str(name->name), safe_str(name->instance));
  }
}

/* Callback for the name-vanished signal */
static void on_name_vanished(PlayerctlPlayerManager *manager,
                             PlayerctlPlayerName *name, gpointer user_data) {
  (void)manager; // suppress unused paramater warning
  PulseData *pulse = user_data;
  if (!pulse || !name) {
    return;
  }

  DEBUG_MSG("INFO:  Received name-vanished for %s (instance: %s)",
            safe_str(name->name), safe_str(name->instance));
  GList *node = find_player_by_instance(*pulse->players, name->instance);
  if (node != NULL) {
    PlayerData *data = node->data;
    *pulse->players = g_list_delete_link(*pulse->players, node);
    DEBUG_MSG("INFO:  Player vanished: %s (instance: %s, source: %d)",
              safe_str(data->name), safe_str(data->instance), data->source);
    player_data_free(data);
  } else {
    DEBUG_MSG("ERROR: Player %s (instance: %s) not found in list",
              safe_str(name->name), safe_str(name->instance));
  }

  print_player_list(*pulse->players, FALSE);
}

/* Free PulseData */
static void pulse_data_free(PulseData *pulse) {
  if (!pulse) {
    return;
  }
  if (pulse->context) {
    pa_context_disconnect(pulse->context);
    pa_context_unref(pulse->context);
    pulse->context = NULL;
  }
  if (pulse->mainloop) {
    pa_glib_mainloop_free(pulse->mainloop);
    pulse->mainloop = NULL;
  }
  g_free(pulse);
}

/* Initialize PulseAudio */
static PulseData *pulse_data_new(GList **players) {
  PulseData *pulse = g_new0(PulseData, 1);
  pulse->players = players;
  pulse->mainloop = pa_glib_mainloop_new(NULL);
  if (!pulse->mainloop) {
    DEBUG_MSG("ERROR: Failed to create PulseAudio GLib mainloop");
    pulse_data_free(pulse);
    return NULL;
  }
  pulse->context =
      pa_context_new(pa_glib_mainloop_get_api(pulse->mainloop), "mprisFetch");
  if (!pulse->context) {
    DEBUG_MSG("ERROR: Failed to create PulseAudio context");
    pulse_data_free(pulse);
    return NULL;
  }
  pa_context_set_state_callback(pulse->context, context_state_cb, pulse);
  if (pa_context_connect(pulse->context, NULL, PA_CONTEXT_NOFLAGS, NULL) < 0) {
    DEBUG_MSG("ERROR: Failed to connect PulseAudio context: %s",
              pa_strerror(pa_context_errno(pulse->context)));
    pulse_data_free(pulse);
    return NULL;
  }
  return pulse;
}

int main(void) {
  GError *error = NULL;

  /* Initialize GLib main loop */
  GMainLoop *loop = g_main_loop_new(NULL, FALSE);

  /* Initialize playerctl manager */
  PlayerctlPlayerManager *manager = playerctl_player_manager_new(&error);
  if (error != NULL) {
    DEBUG_MSG("ERROR: Failed to create player manager: %s", error->message);
    g_error_free(error);
    g_main_loop_unref(loop);
    return 1;
  }

  /* Initialize players list */
  GList *players = NULL;

  /* Initialize PulseAudio */
  PulseData *pulse = pulse_data_new(&players);
  if (!pulse) {
    DEBUG_MSG("ERROR: Failed to initialize PulseAudio");
    g_object_unref(manager);
    g_main_loop_unref(loop);
    return 1;
  }

  /* Load initial players */
  GList *current_players = playerctl_list_players(&error);
  if (error != NULL) {
    DEBUG_MSG("ERROR: Failed to list initial players: %s", error->message);
    g_error_free(error);
    error = NULL;
  } else {
    DEBUG_MSG("INFO:  Found %d initial players",
              g_list_length(current_players));
    if (g_list_length(current_players) == 0) {
      print_player_list(players, FALSE);
    } else {
      for (GList *iter = current_players; iter != NULL; iter = iter->next) {
        PlayerctlPlayerName *n = (PlayerctlPlayerName *)iter->data;
        if (find_player_by_instance(players, n->instance) == NULL) {
          gboolean is_new;
          PlayerData *data = player_data_new(n, pulse, &is_new);
          if (data && is_new) {
            players = g_list_append(players, data);
          }
        }
      }
    }
    g_list_free_full(current_players,
                     (GDestroyNotify)playerctl_player_name_free);
  }

  /* Connect playerctl signals */
  g_signal_connect(manager, "name-appeared", G_CALLBACK(on_name_appeared),
                   pulse);
  g_signal_connect(manager, "name-vanished", G_CALLBACK(on_name_vanished),
                   pulse);

  DEBUG_MSG("INFO:  Listening for player and PulseAudio events...");

  /* Run the main loop */
  g_main_loop_run(loop);

  /* Cleanup */
  g_list_free_full(players, player_data_free);
  g_free(last_json_output);
  g_main_loop_unref(loop);
  g_object_unref(manager);
  pulse_data_free(pulse);

  return 0;
}
