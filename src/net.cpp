#include "net.h"
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include "generated/ca_roots.h"
#include <time.h>
#include <esp_heap_caps.h>

// Why the last request failed, in words, for the setup page and the serial log
static char last_err[160] = "";
const char *net_last_error() { return last_err; }

// The one root certificate this URL's host needs (data/ca_hosts.txt). Parsing all ~30 roots for every
// connection ran out of memory on the real board; one root is about 2 KB.
static const char *root_for(const char *url) {
  const char *h = strstr(url, "://");
  h = h ? h + 3 : url;
  size_t n = strcspn(h, "/:?");
  for (const CaHost &c : CA_HOSTS)
    if (strlen(c.host) == n && !strncmp(h, c.host, n)) return c.pem;
  Serial.printf("[net] no root listed for %.*s, using them all\n", (int)n, h);
  return CA_ROOTS_PEM;
}

int https_get(const char *url, const char *bearer, String &body) { return https_request(url, bearer, nullptr, body); }

int https_request(const char *url, const char *bearer, const char *form, String &body, const char *header, const char *header_value) {
  body = "";
  last_err[0] = 0;
  if (time(nullptr) < 1700000000) {   // certificates can't be checked until the clock is set from the internet
    snprintf(last_err, sizeof last_err, "the display's clock isn't set yet (waiting for internet time)");
    Serial.printf("[net] %s\n", last_err);
    return -2;
  }
  WiFiClientSecure client;
  client.setCACert(root_for(url));

  HTTPClient http;
  http.setTimeout(30000);   // the EIA can take 12+ s for the lower-48 total (measured 13 Nov 2026)
  http.setConnectTimeout(10000);
  http.setUserAgent("GridMixDisplay/" FW_VERSION);
  if (!http.begin(client, url)) return -1;
  if (bearer && *bearer) http.addHeader("Authorization", String("Bearer ") + bearer);
  if (header && header_value) http.addHeader(header, header_value);

  // Big answers (Texas, ~200 KB) go to PSRAM; follow plain redirects (NYISO's archive moves files around)
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  int code;
  if (form) {
    http.addHeader("Content-Type", "application/x-www-form-urlencoded");
    code = http.POST((uint8_t *)form, strlen(form));
  } else {
    code = http.GET();
  }
  if (code > 0) body = http.getString();
  else {
    char tls[96] = "";
    client.lastError(tls, sizeof tls);
    snprintf(last_err, sizeof last_err, "%s%s%s (memory free: %u KB, largest block %u KB)", http.errorToString(code).c_str(),
             tls[0] ? ": " : "", tls, (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));
    Serial.printf("[net] %s -> %d, %s\n", url, code, last_err);
  }
  http.end();
  return code;
}

String url_encode(const char *s) {
  static const char *hex = "0123456789ABCDEF";
  String out;
  for (; s && *s; s++) {
    const unsigned char c = (unsigned char)*s;
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
    else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
  }
  return out;
}
