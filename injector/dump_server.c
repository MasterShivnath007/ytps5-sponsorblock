/*
 * ytps5 proxy / capture helper
 *
 * A tiny HTTP listener on port 4040:
 *   GET  /<videoID>  -> SponsorBlock skipSegments JSON for that video
 *   POST /dump       -> append the raw body to dump.log (debug only)
 *   GET  /ping       -> []
 *
 * The injected JS already falls back to http://127.0.0.1:4040/<videoID>
 * when its direct SponsorBlock fetch is blocked by CSP.
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <curl/curl.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LOG_FILE "/data/ytps5-sponsorblock/dump.log"
#define SRV_LOG "/data/ytps5-sponsorblock/proxy_server.log"
#define CONFIG_FILE "/data/ytps5-sponsorblock/config.txt"
#define MAX_BODY (4 * 1024 * 1024)

static const char *UPDATE_URLS[] = {
  "https://cdn.jsdelivr.net/gh/MasterShivnath007/ytps5-sponsorblock@main/version.json",
  "https://raw.githubusercontent.com/MasterShivnath007/ytps5-sponsorblock/main/version.json",
};
#define UPDATE_URL_COUNT (sizeof(UPDATE_URLS) / sizeof(UPDATE_URLS[0]))
#define API_PREFIX "https://sponsor.ajay.app/api/skipSegments?videoID="
#define API_SUFFIX \
  "&categories=%5B%22sponsor%22%2C%22intro%22%2C%22outro%22%2C%22interaction%22%2C%22selfpromo%22%2C%22preview%22%2C%22filler%22%2C%22music_offtopic%22%5D"

typedef struct {
  char *data;
  size_t len;
  int owned;
} Buffer;

static void logf_(const char *fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  FILE *fp = fopen(SRV_LOG, "a");
  if (fp) {
    fprintf(fp, "%s\n", buf);
    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
  }
}

static void write_dump(const char *body, int len) {
  FILE *fp = fopen(LOG_FILE, "ab");
  if (!fp) return;
  fwrite(body, 1, (size_t)len, fp);
  fputc('\n', fp);
  fflush(fp);
  fsync(fileno(fp));
  fclose(fp);
}

/* check_update comes from the same config.txt the native injector reads.
 * Absent, unreadable or malformed means "enabled", the historical default. */
static int g_check_update = 1;

static int config_key_matches(const char *line, const char *key,
                              const char **value) {
  const char *s = line;
  while (*s == ' ' || *s == '\t') s++;
  if (*s == '#' || *s == ';' || *s == '\n' || *s == '\r' || *s == 0) return 0;
  const char *eq = strchr(s, '=');
  if (!eq) return 0;
  size_t klen = (size_t)(eq - s);
  while (klen && (s[klen - 1] == ' ' || s[klen - 1] == '\t')) klen--;
  if (klen != strlen(key)) return 0;
  for (size_t i = 0; i < klen; i++) {
    if (tolower((unsigned char)s[i]) != tolower((unsigned char)key[i]))
      return 0;
  }
  *value = eq + 1;
  return 1;
}

/* Returns 0, 1, or -1 when the token is not a recognized boolean. */
static int parse_bool_str(const char *v) {
  char buf[16];
  size_t n = 0;
  while (*v == ' ' || *v == '\t' || *v == '"' || *v == '\'') v++;
  while (*v && *v != '\n' && *v != '\r' && *v != ' ' && *v != '\t' &&
         *v != '"' && *v != '\'' && n + 1 < sizeof(buf)) {
    buf[n++] = (char)tolower((unsigned char)*v++);
  }
  buf[n] = 0;
  if (strcmp(buf, "1") == 0 || strcmp(buf, "true") == 0 ||
      strcmp(buf, "yes") == 0 || strcmp(buf, "on") == 0) {
    return 1;
  }
  if (strcmp(buf, "0") == 0 || strcmp(buf, "false") == 0 ||
      strcmp(buf, "no") == 0 || strcmp(buf, "off") == 0) {
    return 0;
  }
  return -1;
}

static int read_check_update(void) {
  FILE *fp = fopen(CONFIG_FILE, "r");
  if (!fp) return 1;
  char line[256];
  int value = 1;
  while (fgets(line, sizeof(line), fp)) {
    const char *v = NULL;
    if (config_key_matches(line, "check_update", &v)) {
      int parsed = parse_bool_str(v);
      if (parsed >= 0) value = parsed;
    }
  }
  fclose(fp);
  return value;
}

/* Rewrite just the check_update line, preserving everything else. */
static int write_check_update(int value) {
  static char in[8192];
  static char out[16384];
  size_t inlen = 0;

  mkdir("/data/ytps5-sponsorblock", 0777);
  FILE *fp = fopen(CONFIG_FILE, "r");
  int too_big = 0;
  if (fp) {
    inlen = fread(in, 1, sizeof(in) - 1, fp);
    /* Refuse to rewrite a config that does not fit in the buffer. */
    if (fgetc(fp) != EOF) too_big = 1;
    fclose(fp);
  }
  if (too_big) {
    logf_("setconfig: %s too large, not rewritten", CONFIG_FILE);
    return 0;
  }
  in[inlen] = 0;

  size_t olen = 0;
  int seen = 0;
  const char *p = in;
  while (*p && olen + 64 < sizeof(out)) {
    const char *nl = strchr(p, '\n');
    size_t llen = nl ? (size_t)(nl - p) + 1 : strlen(p);
    char tmp[256];
    size_t copy = llen < sizeof(tmp) - 1 ? llen : sizeof(tmp) - 1;
    memcpy(tmp, p, copy);
    tmp[copy] = 0;
    const char *v = NULL;
    if (config_key_matches(tmp, "check_update", &v)) {
      olen += (size_t)snprintf(out + olen, sizeof(out) - olen,
                               "check_update=%d\n", value);
      seen = 1;
    } else {
      memcpy(out + olen, p, llen);
      olen += llen;
    }
    p += llen;
  }

  if (!seen) {
    if (olen && out[olen - 1] != '\n') out[olen++] = '\n';
    if (inlen == 0) {
      olen += (size_t)snprintf(
          out + olen, sizeof(out) - olen,
          "# ytps5 config\n"
          "patch_title=PPSA01652\n"
          "allow_y2jb=0\n"
          "check_update=%d\n",
          value);
    } else {
      olen += (size_t)snprintf(out + olen, sizeof(out) - olen,
                               "check_update=%d\n", value);
    }
  }
  if (olen >= sizeof(out)) return 0;

  fp = fopen(CONFIG_FILE, "wb");
  if (!fp) return 0;
  size_t wrote = fwrite(out, 1, olen, fp);
  fflush(fp);
  fsync(fileno(fp));
  fclose(fp);
  return wrote == olen;
}

static size_t curl_write(char *ptr, size_t size, size_t nmemb, void *ud) {
  Buffer *buf = (Buffer *)ud;
  size_t n = size * nmemb;
  char *new_data = (char *)realloc(buf->data, buf->len + n + 1);
  if (!new_data) return 0;
  buf->data = new_data;
  buf->owned = 1;
  memcpy(buf->data + buf->len, ptr, n);
  buf->len += n;
  buf->data[buf->len] = 0;
  return n;
}

static void set_empty(Buffer *out) {
  if (out->owned && out->data) free(out->data);
  out->data = (char *)malloc(3);
  if (out->data) {
    memcpy(out->data, "[]", 3);
    out->len = 2;
    out->owned = 1;
  } else {
    out->data = NULL;
    out->len = 0;
    out->owned = 0;
  }
}

static void fetch_segments(const char *video_id, Buffer *out) {
  out->data = NULL;
  out->len = 0;
  out->owned = 0;

  logf_("fetch start %s", video_id);
  CURL *curl = curl_easy_init();
  logf_("curl_easy_init=%p", (void *)curl);
  if (!curl) return;

  char url[512];
  snprintf(url, sizeof(url), "%s%s%s", API_PREFIX, video_id, API_SUFFIX);

  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, out);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 5L);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "ytps5-sponsorblock/1.0");

  logf_("perform start");
  CURLcode rc = curl_easy_perform(curl);
  logf_("perform rc=%d", (int)rc);
  long status = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
  curl_easy_cleanup(curl);

  if (rc != CURLE_OK || status == 404 || out->len == 0) {
    set_empty(out);
    logf_("segments %s -> [] (curl=%d http=%ld)", video_id, (int)rc,
          status);
    return;
  }

  logf_("segments %s -> %zu bytes (http=%ld)", video_id, out->len, status);
}

static char g_update_cache[4096];
static size_t g_update_len = 0;
static time_t g_update_time = 0;

static void fetch_update(Buffer *out) {
  out->data = NULL;
  out->len = 0;
  out->owned = 0;

  time_t now = time(NULL);
  if (g_update_len && now - g_update_time < 60) {
    out->data = (char *)malloc(g_update_len + 1);
    if (out->data) {
      memcpy(out->data, g_update_cache, g_update_len);
      out->data[g_update_len] = 0;
      out->len = g_update_len;
      out->owned = 1;
    }
    return;
  }

  for (size_t i = 0; i < UPDATE_URL_COUNT; i++) {
    CURL *curl = curl_easy_init();
    if (!curl) return;
    curl_easy_setopt(curl, CURLOPT_URL, UPDATE_URLS[i]);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, out);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 6L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "ytps5-sponsorblock/1.0");

    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(curl);

    if (rc == CURLE_OK && status == 200 && out->len > 0) {
      if (out->len < sizeof(g_update_cache)) {
        memcpy(g_update_cache, out->data, out->len);
        g_update_len = out->len;
        g_update_time = now;
      }
      logf_("update check %zu bytes (http=%ld, url=%zu)", out->len, status, i);
      return;
    }

    logf_("update url %zu failed (curl=%d http=%ld)", i, (int)rc, status);
    if (out->owned && out->data) free(out->data);
    out->data = NULL;
    out->len = 0;
    out->owned = 0;
  }

  set_empty(out);
  logf_("update check: all mirrors failed");
}

static int is_video_id(const char *path) {
  if (!path || path[0] != '/') return 0;
  const char *id = path + 1;
  size_t len = strlen(id);
  if (len < 6 || len > 32) return 0;
  for (size_t i = 0; i < len; ++i) {
    char c = id[i];
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '-' || c == '_')) {
      return 0;
    }
  }
  return 1;
}

static void send_json(int c, const char *body, size_t len) {
  char header[256];
  int hlen = snprintf(header, sizeof(header),
                      "HTTP/1.1 200 OK\r\n"
                      "Access-Control-Allow-Origin: *\r\n"
                      "Cache-Control: no-store\r\n"
                      "Content-Type: application/json\r\n"
                      "Content-Length: %zu\r\n"
                      "Connection: close\r\n\r\n",
                      len);
  send(c, header, (size_t)hlen, 0);
  if (body && len) send(c, body, len, 0);
}

int main(void) {
  int ci = curl_global_init(CURL_GLOBAL_DEFAULT);
  logf_("curl_global_init=%d version=%s", ci, curl_version());
  g_check_update = read_check_update();
  logf_("check_update=%d", g_check_update);

  int s = socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0) {
    logf_("socket failed");
    return 1;
  }
  int one = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(4040);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);

  if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    logf_("bind 4040 failed");
    close(s);
    return 2;
  }
  if (listen(s, 8) != 0) {
    logf_("listen failed");
    close(s);
    return 3;
  }
  logf_("proxy listening on 0.0.0.0:4040");

  for (;;) {
    int c = accept(s, NULL, NULL);
    if (c < 0) continue;

    struct timeval tv = {5, 0};
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    static char header[8192];
    int n = recv(c, header, sizeof(header) - 1, 0);
    if (n <= 0) {
      close(c);
      continue;
    }
    header[n] = 0;

    char method[8] = {0};
    char path[256] = {0};
    sscanf(header, "%7s %255s", method, path);

    int length = 0;
    char *cl = strstr(header, "Content-Length:");
    if (!cl) cl = strstr(header, "content-length:");
    if (cl) length = atoi(cl + 15);
    if (length < 0 || length > MAX_BODY) length = 0;

    if (strncmp(method, "POST", 4) == 0 && strcmp(path, "/dump") == 0) {
      char *end = strstr(header, "\r\n\r\n");
      int already = end ? (int)(n - (end + 4 - header)) : 0;
      if (already < 0) already = 0;

      char *body = (char *)malloc((size_t)length + 1);
      if (body) {
        int got = 0;
        if (already > 0) {
          if (already > length) already = length;
          memcpy(body, end + 4, (size_t)already);
          got = already;
        }
        while (got < length) {
          int r = recv(c, body + got, (size_t)(length - got), 0);
          if (r <= 0) break;
          got += r;
        }
        body[got] = 0;
        write_dump(body, got);
        logf_("dump %d bytes", got);
        free(body);
      }
      send_json(c, "[]", 2);
    } else if (strncmp(method, "POST", 4) == 0 &&
               strcmp(path, "/setconfig") == 0) {
      char *end = strstr(header, "\r\n\r\n");
      int already = end ? (int)(n - (end + 4 - header)) : 0;
      if (already < 0) already = 0;

      char body[512];
      int got = 0;
      if (already > 0) {
        if (already > length) already = length;
        if (already > (int)sizeof(body) - 1) already = (int)sizeof(body) - 1;
        memcpy(body, end + 4, (size_t)already);
        got = already;
      }
      while (got < length && got < (int)sizeof(body) - 1) {
        int r = recv(c, body + got, (size_t)(sizeof(body) - 1 - got), 0);
        if (r <= 0) break;
        got += r;
      }
      body[got] = 0;

      const char *val = NULL;
      int parsed = config_key_matches(body, "check_update", &val)
                       ? parse_bool_str(val)
                       : -1;
      if (parsed >= 0) {
        g_check_update = parsed;
        int ok = write_check_update(g_check_update);
        logf_("setconfig check_update=%d write=%d", g_check_update, ok);
      } else {
        logf_("setconfig ignored body=%s", body);
      }
      send_json(c, "{}", 2);
    } else if (strcmp(path, "/config") == 0) {
      const char *body = g_check_update ? "{\"check_update\":true}"
                                        : "{\"check_update\":false}";
      send_json(c, body, strlen(body));
    } else if (strcmp(path, "/update") == 0) {
      if (!g_check_update) {
        logf_("update check disabled by config");
        send_json(c, "{}", 2);
      } else {
        Buffer out = {0, 0, 0};
        fetch_update(&out);
        if (!out.data) {
          send_json(c, "{}", 2);
        } else {
          send_json(c, out.data, out.len);
          if (out.owned) free(out.data);
        }
      }
    } else if (is_video_id(path)) {
      Buffer out = {0, 0, 0};
      fetch_segments(path + 1, &out);
      if (!out.data) {
        send_json(c, "[]", 2);
      } else {
        send_json(c, out.data, out.len);
        if (out.owned) free(out.data);
      }
    } else {
      logf_("request %s %s", method, path);
      send_json(c, "[]", 2);
    }

    close(c);
  }
}
