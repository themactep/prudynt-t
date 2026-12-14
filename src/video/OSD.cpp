#include "video/OSD.hpp"
#include "config/Config.hpp"
#include "util/OSDFont.hpp"
#include "util/Logger.hpp"
#include "util/WorkerUtils.hpp"
#include "stream/globals.hpp"
#include "isp/imp_hal.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <json_config.h>
#include <memory>
#include <pthread.h>
#include <sstream>
#include <unistd.h>
#include <vector>

#ifdef USE_OSD_FONT_LIBSCHRIFT
#include "schrift.h"
#endif

namespace {
constexpr const char *PRIMARY_ISP_STATS = "/proc/jz/isp/isp-m0";
constexpr const char *SECONDARY_ISP_STATS = "/tmp/test-isp-m0";
constexpr float MAX_ANALOG_GAIN = 160.0f;
constexpr float MAX_DIGITAL_GAIN = 80.0f;
constexpr float DEFAULT_DAY_BRIGHTNESS = 70.0f;
constexpr float DEFAULT_NIGHT_BRIGHTNESS = 25.0f;

} // namespace

// -- helpers ----------------------------------------------------------

static unsigned long getSystemUptime() {
  struct sysinfo info;
  if (sysinfo(&info) != 0)
    return 0;
  return info.uptime;
}

static int getIp(char *addressBuffer) {
  struct ifaddrs *ifAddrStruct = nullptr;
  getifaddrs(&ifAddrStruct);
  for (auto *ifa = ifAddrStruct; ifa; ifa = ifa->ifa_next) {
    if (ifa->ifa_addr && ifa->ifa_addr->sa_family == AF_INET) {
      struct sockaddr_in *sin = (struct sockaddr_in *)ifa->ifa_addr;
      // skip loopback
      if (sin->sin_addr.s_addr == htonl(INADDR_LOOPBACK))
        continue;
      inet_ntop(AF_INET, &sin->sin_addr, addressBuffer, INET_ADDRSTRLEN);
    }
  }
  if (ifAddrStruct)
    freeifaddrs(ifAddrStruct);
  return 0;
}

// -- BrightnessMeter --------------------------------------------------

OSD::BrightnessMeter::BrightnessMeter()
    : history{}, historyIndex(0), historyFilled(false), lastReadFailed(false) {
  history.fill(-1.0f);
}

bool OSD::BrightnessMeter::readIspStats(IspStats &stats) {
  const char *activePath = PRIMARY_ISP_STATS;
  std::ifstream file(activePath);
  if (!file.is_open()) {
    file.open(SECONDARY_ISP_STATS);
    if (file.is_open())
      activePath = SECONDARY_ISP_STATS;
  }
  if (!file.is_open()) {
    if (!lastReadFailed)
      LOG_WARN("BrightnessMeter: unable to read ISP stats from " << PRIMARY_ISP_STATS);
    lastReadFailed = true;
    return false;
  }
  lastReadFailed = false;
  bool parsed = false;
  std::string line;
  while (std::getline(file, line)) {
    if (line.find("ISP Runing Mode :") != std::string::npos) {
      char mb[32] = {};
      if (sscanf(line.c_str(), "ISP Runing Mode : %31s", mb) == 1) {
        stats.mode = mb;
        parsed = true;
      }
    } else if (line.find("SENSOR Integration Time :") != std::string::npos) {
      sscanf(line.c_str(), "SENSOR Integration Time : %d", &stats.integrationTime);
      parsed = true;
    } else if (line.find("SENSOR Max Integration Time :") != std::string::npos) {
      sscanf(line.c_str(), "SENSOR Max Integration Time : %d", &stats.maxIntegrationTime);
      parsed = true;
    } else if (line.find("SENSOR analog gain :") != std::string::npos) {
      sscanf(line.c_str(), "SENSOR analog gain : %d", &stats.analogGain);
      parsed = true;
    } else if (line.find("SENSOR digital gain :") != std::string::npos) {
      sscanf(line.c_str(), "SENSOR digital gain : %d", &stats.digitalGain);
      parsed = true;
    } else if (line.find("ISP digital gain :") != std::string::npos) {
      sscanf(line.c_str(), "ISP digital gain : %d", &stats.ispDigitalGain);
      parsed = true;
    } else if (line.find("ISP EV value:") != std::string::npos) {
      sscanf(line.c_str(), "ISP EV value: %d", &stats.evValue);
      parsed = true;
    } else if (line.find("Brightness :") != std::string::npos) {
      sscanf(line.c_str(), "Brightness : %d", &stats.currentBrightness);
      parsed = true;
    }
  }
  return parsed;
}

float OSD::BrightnessMeter::computeFromStats(const IspStats &stats, std::string &mode) const {
  std::string ispMode = stats.mode;
  if (!ispMode.empty())
    std::transform(ispMode.begin(), ispMode.end(), ispMode.begin(),
                   [](unsigned char c) { return std::toupper(c); });

  float brightness = -1.0f;
  if (stats.integrationTime >= 0 && stats.maxIntegrationTime > 0) {
    float er = (float)stats.integrationTime / (float)stats.maxIntegrationTime;
    brightness = (1.0f - er) * 100.0f;
    if (stats.analogGain >= 0)
      brightness /= 1.0f + (float)stats.analogGain / MAX_ANALOG_GAIN;
    if (stats.ispDigitalGain > 0)
      brightness /= 1.0f + (float)stats.ispDigitalGain / MAX_DIGITAL_GAIN;
    brightness = std::clamp(brightness, 0.0f, 100.0f);
    mode = ispMode.empty() ? "UNKNOWN" : ispMode;
    return brightness;
  }
  if (stats.currentBrightness >= 0) {
    brightness = ((float)stats.currentBrightness / 255.0f) * 100.0f;
    brightness = std::clamp(brightness, 0.0f, 100.0f);
    mode = ispMode.empty() ? "UNKNOWN" : ispMode;
    return brightness;
  }
  if (!ispMode.empty()) {
    mode = ispMode;
    return ispMode == "DAY" ? DEFAULT_DAY_BRIGHTNESS : DEFAULT_NIGHT_BRIGHTNESS;
  }
  return -1.0f;
}

float OSD::BrightnessMeter::fallbackTimeBased(std::string &mode) const {
  time_t now = time(nullptr);
  if (now == (time_t)-1) { mode = "UNKNOWN"; return -1.0f; }
  struct tm *ti = localtime(&now);
  if (!ti) { mode = "UNKNOWN"; return -1.0f; }
  bool isDay = ti->tm_hour >= 6 && ti->tm_hour <= 18;
  mode = isDay ? "DAY" : "NIGHT";
  return isDay ? DEFAULT_DAY_BRIGHTNESS : DEFAULT_NIGHT_BRIGHTNESS;
}

void OSD::BrightnessMeter::updateHistory(float value) {
  history[historyIndex] = value;
  historyIndex = (historyIndex + 1) % history.size();
  if (historyIndex == 0) historyFilled = true;
}

float OSD::BrightnessMeter::historyAverage() const {
  size_t limit = historyFilled ? history.size() : historyIndex;
  if (limit == 0) return -1.0f;
  float sum = 0.0f;
  size_t count = 0;
  for (size_t i = 0; i < limit; ++i)
    if (history[i] >= 0.0f) { sum += history[i]; ++count; }
  return count ? sum / (float)count : -1.0f;
}

OSD::BrightnessSample OSD::BrightnessMeter::measure() {
  BrightnessSample sample;
  IspStats stats;
  std::string mode;

  /* Photosensing delegated to daynightd.
   * Read brightness and gain from daynightd's files for OSD overlay. */
  if (cfg && cfg->get<bool>("daynight.enabled")) {
    FILE *fp = fopen("/run/thingino/daynight_brightness", "r");
    if (fp) {
      char buf[32];
      if (fgets(buf, sizeof(buf), fp)) {
        int pct = atoi(buf);
        if (pct >= 0) {
          sample.current = (float)pct;
          sample.total_gain = pct;  /* brightness % is the unified metric */
          /* Try to get mode string from mode file */
          FILE *mf = fopen("/run/thingino/daynight_mode", "r");
          if (mf) {
            char mbuf[16];
            if (fgets(mbuf, sizeof(mbuf), mf)) {
              size_t l = strlen(mbuf);
              while (l > 0 && (mbuf[l-1] == '\n' || mbuf[l-1] == ' '))
                mbuf[--l] = '\0';
              sample.mode = mbuf;
              if (!sample.mode.empty())
                std::transform(sample.mode.begin(), sample.mode.end(),
                               sample.mode.begin(),
                               [](unsigned char c) { return std::toupper(c); });
            }
            fclose(mf);
          }
          if (sample.mode.empty()) sample.mode = "DAYNIGHTD";
          updateHistory(sample.current);
          sample.average = historyAverage();
          if (sample.average < 0.0f) sample.average = sample.current;
          sample.valid = true;
          fclose(fp);
          return sample;
        }
      }
      fclose(fp);
    }
  }

  float brightness = -1.0f;
  if (readIspStats(stats)) brightness = computeFromStats(stats, mode);
  if (brightness < 0.0f) brightness = fallbackTimeBased(mode);
  sample.current = brightness;
  if (!mode.empty()) sample.mode = mode;
  if (brightness >= 0.0f) {
    updateHistory(brightness);
    sample.average = historyAverage();
    if (sample.average < 0.0f) sample.average = brightness;
    sample.valid = true;
  }
  return sample;
}

std::string OSD::buildBrightnessText(const BrightnessSample &sample) {
  if (sample.total_gain < 0) return "--";
  char buf[16];
  snprintf(buf, sizeof(buf), "%d", sample.total_gain);
  return buf;
}

void OSD::updateBrightnessText() {
  BrightnessSample sample = brightnessMeter.measure();
  if (!sample.valid) sample.mode = "UNAVAIL";
  std::string text = buildBrightnessText(sample);
  if (text.empty()) text = "Brightness unavailable";
  lastBrightnessText = text;
}

// -- element loading from JSON ----------------------------------------

void OSD::loadElements() {
  elements_.clear();

  std::string path = "osd.sei.entries";
  JsonValue *cfgJson = cfg->jsonConfig;
  if (!cfgJson) return;

  JsonValue *elems = get_nested_item(cfgJson, path.c_str());
  if (!elems || elems->type != JSON_OBJECT) return;

  json_object_object_foreach(elems, key, val) {
    if (!val || val->type != JSON_OBJECT) continue;

    OSDElement el;
    el.name = key;

    JsonValue *t = get_object_item(val, "type");
    if (t && t->type == JSON_STRING && t->value.string)
      el.type = t->value.string;

    JsonValue *f = get_object_item(val, "format");
    if (f && f->type == JSON_STRING && f->value.string)
      el.format = f->value.string;

    JsonValue *p = get_object_item(val, "position");
    if (p && p->type == JSON_STRING && p->value.string)
      el.position = p->value.string;

    if (el.type == "text" && !el.format.empty())
      el.text = el.format;

    // timestamp and hostname appear in the RTP subtitle track
    el.in_subtitle = (el.type == "timestamp" || el.type == "hostname");

    if (!el.type.empty())
      elements_.push_back(std::move(el));
  }

}

// -- text generation per element --------------------------------------

void OSD::updateElementText() {
  char buf[64];
  unsigned long uptime = 0;

  for (auto &el : elements_) {
    if (el.type == "timestamp") {
      strftime(buf, sizeof(buf), el.format.c_str(), ltime);
      el.text = buf;
    } else if (el.type == "hostname") {
      el.text = hostname;
    } else if (el.type == "ipaddress") {
      el.text = ip;
    } else if (el.type == "uptime") {
      if (uptime == 0) uptime = getSystemUptime();
      unsigned long d = uptime / 86400;
      unsigned long h = (uptime % 86400) / 3600;
      unsigned long m = (uptime % 3600) / 60;
      snprintf(buf, sizeof(buf), el.format.c_str(), d, h, m);
      el.text = buf;
    } else if (el.type == "gain") {
      el.text = lastBrightnessText;
    } else if (el.type == "text") {
      // static text, already set by loadElements from format field
    }
  }
}

// -- burned-in timestamp overlay --------------------------------------
#ifdef OSD_BURN_TIMESTAMP

// Parse a hex color string "#RRGGBBAA" (or "RRGGBBAA") into BGRA bytes.
// Returns true on success; output is unchanged on failure.
static bool parseHexColor(const char *hex, uint8_t bgra[4]) {
  if (!hex) return false;
  if (*hex == '#') ++hex;
  if (strlen(hex) != 8) return false;
  auto hexNib = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  int r, g, b, a;
  if ((r = (hexNib(hex[0]) << 4) | hexNib(hex[1])) < 0) return false;
  if ((g = (hexNib(hex[2]) << 4) | hexNib(hex[3])) < 0) return false;
  if ((b = (hexNib(hex[4]) << 4) | hexNib(hex[5])) < 0) return false;
  if ((a = (hexNib(hex[6]) << 4) | hexNib(hex[7])) < 0) return false;
  bgra[0] = (uint8_t)b;
  bgra[1] = (uint8_t)g;
  bgra[2] = (uint8_t)r;
  bgra[3] = (uint8_t)a;
  return true;
}

#ifdef USE_OSD_FONT_LIBSCHRIFT

namespace {
constexpr const char *kBurninFontPath = "/usr/share/fonts/default.ttf";
// Sanity bound on a single rasterized glyph's dimensions, well above
// anything kBurninMaxScale can produce -- guards the malloc size against
// a corrupt font reporting a huge or negative minWidth/minHeight.
constexpr int kMaxGlyphDim = 2048;

void schriftSetPixel(uint8_t *image, int x, int y, const uint8_t *color,
                     uint8_t alpha, int width, int height) {
  if (x < 0 || x >= width || y < 0 || y >= height) return;
  int idx = (y * width + x) * 4;
  uint8_t beta = 255 - alpha;
  image[idx + 0] = (uint8_t)(((color[0] * alpha) / 255) + ((image[idx + 0] * beta) / 255));
  image[idx + 1] = (uint8_t)(((color[1] * alpha) / 255) + ((image[idx + 1] * beta) / 255));
  image[idx + 2] = (uint8_t)(((color[2] * alpha) / 255) + ((image[idx + 2] * beta) / 255));
  image[idx + 3] = (uint8_t)(alpha + ((image[idx + 3] * beta) / 255));
}
} // namespace

void OSD::initTimestampFont() {
  textRenderingAvailable_ = false;

  if (access(kBurninFontPath, R_OK) != 0) {
    LOG_ERROR("OSD: burn-in font missing or unreadable: " << kBurninFontPath);
    return;
  }
  std::ifstream fontFile(kBurninFontPath, std::ios::binary | std::ios::ate);
  if (!fontFile.is_open()) {
    LOG_ERROR("OSD: unable to open burn-in font: " << kBurninFontPath);
    return;
  }
  size_t fileSize = (size_t)fontFile.tellg();
  fontData_.assign(fileSize, 0);
  fontFile.seekg(0, std::ios::beg);
  fontFile.read(reinterpret_cast<char *>(fontData_.data()), (std::streamsize)fileSize);
  fontFile.close();

  sft_ = new SFT();
  sft_->flags = SFT_DOWNWARD_Y;
  sft_->font = sft_loadmem(fontData_.data(), fontData_.size());
  if (!sft_->font) {
    LOG_ERROR("OSD: unable to parse burn-in font: " << kBurninFontPath);
    delete sft_;
    sft_ = nullptr;
    fontData_.clear();
    fontData_.shrink_to_fit();
    return;
  }

  // Actual xScale/yScale/yOffset are set per-render from ts_scale_ (see
  // renderTimestamp() below) so osd.burnin.scale takes effect live without
  // a restart, same as the bitmap-font build.
  textRenderingAvailable_ = true;
}

void OSD::shutdownTimestampFont() {
  glyphs_.clear();
  if (sft_) {
    if (sft_->font)
      sft_freefont(sft_->font);
    delete sft_;
    sft_ = nullptr;
  }
  // Free only after sft_freefont(), which may still read the backing bytes.
  fontData_.clear();
  fontData_.shrink_to_fit();
  textRenderingAvailable_ = false;
}

// Rasterizes and caches any not-yet-seen glyphs in `characters` at the
// current sft_->xScale/yScale. No-op for characters already cached (the
// common case -- most of a timestamp's glyphs repeat every second).
//
// Every character seen gets a cache entry, even on lookup failure or a
// zero-size raster (e.g. space): leaving it uncached would make the
// caller retry sft_lookup()/sft_gmetrics() on every single render for
// that character forever, and -- for a real but invisible glyph like
// space -- would drop it from the rendered text entirely, since only
// cached glyphs contribute their advance width to the layout.
int OSD::libschriftRenderGlyph(const char *characters) {
  if (!sft_ || !textRenderingAvailable_ || !characters)
    return -1;

  while (*characters) {
    // Single-byte (ASCII) text only: UTF-8 multibyte characters would be
    // looked up per byte and render as garbage.  Use the Unifont bitmap
    // build for Cyrillic and other non-ASCII formats.
    char c = *characters;
    if (glyphs_.count(c)) {
      ++characters;
      continue;
    }

    Glyph g;
    SFT_GMetrics gmetrics;
    SFT_Glyph glyph;
    if (sft_lookup(sft_, (unsigned char)c, &glyph) == 0 &&
        sft_gmetrics(sft_, glyph, &gmetrics) == 0) {
      g.advance = (int)gmetrics.advanceWidth;
      g.xmin = (int)gmetrics.leftSideBearing;
      g.ymin = gmetrics.yOffset;

      // Zero-size glyphs (space) need no raster -- skip straight past the
      // malloc, whose return value for a 0-byte request is implementation
      // defined, rather than relying on it to signal "nothing to draw".
      if (gmetrics.minWidth > 0 && gmetrics.minHeight > 0 &&
          gmetrics.minWidth <= kMaxGlyphDim && gmetrics.minHeight <= kMaxGlyphDim) {
        SFT_Image imageBuffer;
        imageBuffer.width = gmetrics.minWidth;
        imageBuffer.height = gmetrics.minHeight;
        std::unique_ptr<void, decltype(&free)> pixels(
            malloc((size_t)imageBuffer.width * imageBuffer.height), &free);
        imageBuffer.pixels = pixels.get();

        if (imageBuffer.pixels && sft_render(sft_, glyph, imageBuffer) == 0) {
          g.width = imageBuffer.width;
          g.height = imageBuffer.height;
          const uint8_t *px = (const uint8_t *)imageBuffer.pixels;
          g.bitmap.assign(px, px + (size_t)g.width * g.height);
        }
        // pixels frees itself here regardless of how the block above exits.
      }
    }
    // Lookup/gmetrics failure leaves g at its defaults (zero advance) --
    // same effect as the old uncached-miss behavior, just cached now.
    glyphs_[c] = std::move(g);
    ++characters;
  }
  return 0;
}

void OSD::renderTimestamp(const char *text) {
  if (!textRenderingAvailable_ || !sft_) {
    // Font failed to load at startup; leave the region empty rather than
    // draw garbage. updateTimestampOverlay() still runs normally.
    ts_width_ = 0;
    ts_height_ = 0;
    ts_buf_.clear();
    return;
  }

  const int scale = ts_scale_;
  // Map the same osd.burnin.scale/auto-scale integer the bitmap fonts use
  // to a libschrift pixel size, roughly matching their on-screen height
  // (an 8px-tall bitmap glyph at scale N is N*8px tall).
  const int fontSize = scale * 8;
  if (fontSize != lastFontSize_) {
    glyphs_.clear();
    sft_->xScale = fontSize;
    sft_->yScale = fontSize;
    int yoff = (int)std::round((float)fontSize * 0.1f);
    sft_->yOffset = yoff < 1 ? 1 : yoff;
    lastFontSize_ = fontSize;
  }

  // Covers the strftime() output plus " PRIVACY"; unlike a fixed bitmap
  // font, any codepoint the loaded TTF has works here, not just a
  // preloaded set -- so custom osd.burnin.format strings (weekday/month
  // names, etc.) render correctly too.
  libschriftRenderGlyph(text);

  const int outline = std::max(1, scale / 2);
  uint8_t fill_color[4] = {255, 255, 255, 255};
  uint8_t outline_color[4] = {0, 0, 0, 255};
  if (cfg) {
    if (cfg->osd.burnin.fill_color && cfg->osd.burnin.fill_color[0])
      parseHexColor(cfg->osd.burnin.fill_color, fill_color);
    if (cfg->osd.burnin.outline_color && cfg->osd.burnin.outline_color[0])
      parseHexColor(cfg->osd.burnin.outline_color, outline_color);
  }

  int textW = 0, textH = 0;
  for (const char *p = text; *p; ++p) {
    auto it = glyphs_.find(*p);
    if (it != glyphs_.end()) {
      textW += it->second.advance;
      textH = std::max(textH, it->second.height);
    }
  }
  textH += (int)sft_->yScale;

  const int pad = scale * 2;
  int w = textW + pad * 2 + outline * 2;
  int h = textH + pad * 2;
  if (w & 1)
    ++w; // IMP regions expect an even width

  ts_width_ = (uint16_t)w;
  ts_height_ = (uint16_t)h;
  ts_buf_.assign((size_t)w * h * 4, 0);
  uint8_t *img = ts_buf_.data();

  if (cfg && cfg->osd.burnin.background_color && cfg->osd.burnin.background_color[0]) {
    uint8_t bg[4] = {0, 0, 0, 110};
    parseHexColor(cfg->osd.burnin.background_color, bg);
    if (bg[3] != 0) {
      for (int i = 0; i < w * h; ++i) {
        img[i * 4 + 0] = bg[0];
        img[i * 4 + 1] = bg[1];
        img[i * 4 + 2] = bg[2];
        img[i * 4 + 3] = bg[3];
      }
    }
  }

  int penX = pad + outline;
  int penY = pad;
  for (const char *p = text; *p; ++p) {
    auto it = glyphs_.find(*p);
    if (it == glyphs_.end())
      continue;
    const Glyph &g = it->second;
    int x = penX + g.xmin;
    int y = penY + (int)sft_->yScale + g.ymin;

    if (outline_color[3] != 0 && outline > 0) {
      for (int j = -outline; j <= outline; ++j) {
        for (int i = -outline; i <= outline; ++i) {
          if (i * i + j * j > outline * outline)
            continue;
          for (int gy = 0; gy < g.height; ++gy)
            for (int gx = 0; gx < g.width; ++gx)
              if (g.bitmap[gy * g.width + gx] & 0x80)
                schriftSetPixel(img, x + gx + i, y + gy + j, outline_color,
                                outline_color[3], w, h);
        }
      }
    }
    if (fill_color[3] != 0) {
      for (int gy = 0; gy < g.height; ++gy) {
        for (int gx = 0; gx < g.width; ++gx) {
          uint8_t a = g.bitmap[gy * g.width + gx];
          if (a)
            schriftSetPixel(img, x + gx, y + gy, fill_color, a, w, h);
        }
      }
    }
    penX += g.advance;
  }
}

#else // !USE_OSD_FONT_LIBSCHRIFT -- fixed bitmap font (default)

void OSD::renderTimestamp(const char *text) {
  const int scale = ts_scale_;
  const int pad = scale * 2;
  const int cell = (osdfont::WIDTH + 1) * scale; // glyph width + 1 column spacing

  // Decode UTF-8 into codepoints so multi-byte text (e.g. Cyrillic in
  // the format string) renders one glyph per character and the width
  // math counts glyphs, not bytes.
  std::vector<uint32_t> cps;
  for (const char *p = text; *p;) {
    unsigned char c = (unsigned char)*p;
    if (c < 0x80) {
      cps.push_back(c);
      ++p;
    } else if ((c & 0xE0) == 0xC0 && p[1]) {
      cps.push_back(((uint32_t)(c & 0x1F) << 6) | (uint32_t)(p[1] & 0x3F));
      p += 2;
    } else if ((c & 0xF0) == 0xE0 && p[1] && p[2]) {
      cps.push_back(((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) |
                    (uint32_t)(p[2] & 0x3F));
      p += 3;
    } else if ((c & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) {
      cps.push_back(((uint32_t)(c & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) |
                    ((uint32_t)(p[2] & 0x3F) << 6) | (uint32_t)(p[3] & 0x3F));
      p += 4;
    } else {
      ++p; // malformed or truncated sequence: skip the lead byte
    }
  }

  int n = (int)cps.size();
  int textW = n * cell;
  if (textW > 0)
    textW -= scale; // trailing char has no spacing

  int w = textW + pad * 2;
  int h = osdfont::HEIGHT * scale + pad * 2;
  if (w & 1)
    ++w; // IMP regions expect an even width

  ts_width_ = (uint16_t)w;
  ts_height_ = (uint16_t)h;
  ts_buf_.assign((size_t)w * h * 4, 0);
  uint8_t *img = ts_buf_.data();

  // Subtle dark background box (optional).
  if (cfg && cfg->osd.burnin.background_color && cfg->osd.burnin.background_color[0]) {
    uint8_t bg[4] = {0, 0, 0, 110}; // B, G, R, A default
    parseHexColor(cfg->osd.burnin.background_color, bg);
    if (bg[3] != 0) {
      for (int i = 0; i < w * h; ++i) {
        img[i * 4 + 0] = bg[0];
        img[i * 4 + 1] = bg[1];
        img[i * 4 + 2] = bg[2];
        img[i * 4 + 3] = bg[3];
      }
    }
  }

  uint8_t fill_color[4] = {255, 255, 255, 255};   // default: opaque white
  uint8_t outline_color[4] = {0, 0, 0, 255};       // default: opaque black
  const int outline = std::max(1, scale / 2);       // halo thickness (px)

  // Apply color overrides from config.
  if (cfg) {
    if (cfg->osd.burnin.fill_color && cfg->osd.burnin.fill_color[0])
      parseHexColor(cfg->osd.burnin.fill_color, fill_color);
    if (cfg->osd.burnin.outline_color && cfg->osd.burnin.outline_color[0])
      parseHexColor(cfg->osd.burnin.outline_color, outline_color);
  }

  // Stamp a solid scalexscale block at a destination top-left position
  // with source-over alpha blending.
  auto putBlock = [&](int dx, int dy, const uint8_t *color) {
    int sa = color[3];
    if (sa == 0) return;
    int inv_sa = 255 - sa;
    for (int yy = 0; yy < scale; ++yy) {
      for (int xx = 0; xx < scale; ++xx) {
        int px = dx + xx, py = dy + yy;
        if (px < 0 || px >= w || py < 0 || py >= h)
          continue;
        int idx = (py * w + px) * 4;
        if (sa == 255) {
          img[idx + 0] = color[0];
          img[idx + 1] = color[1];
          img[idx + 2] = color[2];
          img[idx + 3] = 255;
        } else {
          img[idx + 0] = (uint8_t)((sa * color[0] + inv_sa * img[idx + 0]) / 255);
          img[idx + 1] = (uint8_t)((sa * color[1] + inv_sa * img[idx + 1]) / 255);
          img[idx + 2] = (uint8_t)((sa * color[2] + inv_sa * img[idx + 2]) / 255);
          img[idx + 3] = (uint8_t)(sa + (inv_sa * img[idx + 3]) / 255);
        }
      }
    }
  };

  // Iterate every set glyph pixel of the whole string, applying `fn`.
  auto forEachGlyphPixel = [&](const std::function<void(int, int)> &fn) {
    int penX = pad;
    for (uint32_t cp : cps) {
      const uint8_t *g = osdfont::glyphForCp(cp);
      if (g) {
        for (int ry = 0; ry < osdfont::HEIGHT; ++ry) {
          uint8_t bits = g[ry];
          for (int rx = 0; rx < osdfont::WIDTH; ++rx) {
            if (bits & osdfont::columnMask(rx))
              fn(penX + rx * scale, pad + ry * scale);
          }
        }
      }
      penX += cell;
    }
  };

  // Pass 1: outline halo --- dilate each set pixel by `outline` px (circular).
  // Skip if outline alpha is zero.
  if (outline_color[3] != 0) {
    forEachGlyphPixel([&](int bx, int by) {
      for (int oy = -outline; oy <= outline; ++oy)
        for (int ox = -outline; ox <= outline; ++ox)
          if (ox * ox + oy * oy <= outline * outline)
            putBlock(bx + ox, by + oy, outline_color);
    });
  }

  // Pass 2: fill on top of the halo.
  // Skip if fill alpha is zero.
  if (fill_color[3] != 0) {
    forEachGlyphPixel([&](int bx, int by) { putBlock(bx, by, fill_color); });
  }
}

#endif // USE_OSD_FONT_LIBSCHRIFT

bool OSD::getBurninRect(int &x, int &y, int &w, int &h) const {
  if (!cfg || !cfg->osd.burnin.enabled)
    return false;
  if (cfg->osd.burnin.substream_disabled && is_substream_)
    return false;
  if (!ts_region_created_ || ts_width_ == 0 || ts_height_ == 0)
    return false;
  x = ts_margin_;
  y = ts_margin_;
  w = ts_width_;
  h = ts_height_;
  return true;
}

void OSD::updateTimestampOverlay() {
  char base[64];
  const char *fmt = (cfg && cfg->osd.burnin.format && cfg->osd.burnin.format[0])
                        ? cfg->osd.burnin.format : "%F %T";
  if (strftime(base, sizeof(base), fmt, ltime) == 0)
    return;

  // Replace @b token with Swatch Internet Time (.beats).
  if (strstr(base, "@b")) {
    time_t now = time(nullptr);
    struct tm utc;
    gmtime_r(&now, &utc);
    int secs = utc.tm_hour * 3600 + utc.tm_min * 60 + utc.tm_sec + 3600;
    if (secs >= 86400) secs -= 86400;
    int beats = (secs * 1000) / 86400;
    char beatstr[8];
    snprintf(beatstr, sizeof(beatstr), "@%03d", beats);
    std::string tmp(base);
    size_t pos = tmp.find("@b");
    if (pos != std::string::npos)
      tmp.replace(pos, 2, beatstr);
    strncpy(base, tmp.c_str(), sizeof(base) - 1);
    base[sizeof(base) - 1] = '\0';
  }

  // Append a "PRIVACY" status word after the date while privacy is active on
  // this channel. The overlay stays visible (layer 1) above the privacy cover.
  bool privacy_active = false;
  for (auto v : global_video) {
    if (v && v->encChn == encChn) {
      privacy_active = v->privacy_requested.load(std::memory_order_acquire);
      break;
    }
  }

  char text[72];
  snprintf(text, sizeof(text), "%s%s", base,
           privacy_active ? " PRIVACY" : "");

  // Runtime scale update --- read from config so changes take effect
  // immediately after saving, no restart required.
  int new_scale = ts_scale_;
  if (cfg && cfg->osd.burnin.scale > 0)
    new_scale = std::clamp(cfg->osd.burnin.scale, 1, kBurninMaxScale);
  else
    new_scale = std::clamp(stream_width / 480, 1, kBurninMaxScale);
  bool scale_changed = (new_scale != ts_scale_);
  if (scale_changed)
    ts_scale_ = new_scale;

  // While the region is missing, attempts are paced by ts_retry_.
  if (!ts_region_created_ && !ts_retry_.due())
    return;

  bool need_render = !ts_region_created_ || scale_changed || last_ts_text_ != text;
  uint16_t prevW = ts_width_, prevH = ts_height_;
  if (need_render) {
    renderTimestamp(text);
    last_ts_text_ = text;
  }

  if (!ts_region_created_) {
    // The OSD group is created and bound by IMPEncoder after this object is
    // constructed, so we register the region on the first periodic update
    // once the pipeline is live. A failed step releases what was set up,
    // leaves ts_region_created_ false and lets ts_retry_ schedule the next
    // attempt. Before, the return codes after CreateRgn were ignored, so one
    // failure meant no timestamp for the life of the process and nothing in
    // the log.
    ts_rgn_ = IMP_OSD_CreateRgn(nullptr);
    if (ts_rgn_ == INVHANDLE) {
      timestampRegionFailed("IMP_OSD_CreateRgn", INVHANDLE);
      return;
    }
    int ret = IMP_OSD_RegisterRgn(ts_rgn_, osdGrp, nullptr);
    if (ret != 0) {
      IMP_OSD_DestroyRgn(ts_rgn_);
      ts_rgn_ = INVHANDLE;
      timestampRegionFailed("IMP_OSD_RegisterRgn", ret);
      return;
    }

    memset(&ts_attr_, 0, sizeof(ts_attr_));
    ts_attr_.type = OSD_REG_PIC;
    ts_attr_.fmt = PIX_FMT_BGRA;
    ts_attr_.rect.p0.x = ts_margin_;
    ts_attr_.rect.p0.y = ts_margin_;
    ts_attr_.rect.p1.x = ts_margin_ + ts_width_ - 1;
    ts_attr_.rect.p1.y = ts_margin_ + ts_height_ - 1;
    ts_attr_.data.picData.pData = ts_buf_.data();
    ret = IMP_OSD_SetRgnAttr(ts_rgn_, &ts_attr_);
    if (ret != 0) {
      destroyTimestampRegion();
      timestampRegionFailed("IMP_OSD_SetRgnAttr", ret);
      return;
    }

    IMPOSDGrpRgnAttr grp;
    memset(&grp, 0, sizeof(grp));
    grp.show = 1;
    // Higher layer = closer to the front. Keep the timestamp one above the
    // privacy cover (layer 1) so it stays visible over the privacy screen.
    grp.layer = 2;
    grp.gAlphaEn = 1; // per-pixel alpha blending
    grp.fgAlhpa = 255;
    grp.bgAlhpa = 0;
    ret = IMP_OSD_SetGrpRgnAttr(ts_rgn_, osdGrp, &grp);
    if (ret != 0) {
      destroyTimestampRegion();
      timestampRegionFailed("IMP_OSD_SetGrpRgnAttr", ret);
      return;
    }

    if (!osd_group_started_) {
      ret = IMP_OSD_Start(osdGrp);
      if (ret != 0) {
        destroyTimestampRegion();
        timestampRegionFailed("IMP_OSD_Start", ret);
        return;
      }
      osd_group_started_ = true;
    }
    ts_region_created_ = true;
    LOG_INFO("OSD: burned-in timestamp overlay enabled ("
             << ts_width_ << "x" << ts_height_ << ", scale " << ts_scale_
             << ", failed attempts " << ts_retry_.failures() << ")");
    ts_retry_.reset();
  } else if (need_render) {
    if (ts_width_ != prevW || ts_height_ != prevH) {
      ts_attr_.rect.p1.x = ts_margin_ + ts_width_ - 1;
      ts_attr_.rect.p1.y = ts_margin_ + ts_height_ - 1;
      ts_attr_.data.picData.pData = ts_buf_.data();
      IMP_OSD_SetRgnAttr(ts_rgn_, &ts_attr_);
    } else {
      ts_attr_.data.picData.pData = ts_buf_.data();
      IMP_OSD_UpdateRgnAttrData(ts_rgn_, &ts_attr_.data);
    }
  }
  // The overlay stays visible during privacy: its region sits at layer 1,
  // above the privacy cover (layer 0), so the timestamp is composited on top
  // of the black privacy screen.
}

void OSD::timestampRegionFailed(const char *call, int ret) {
  if (ts_retry_.failed())
    LOG_ERROR("OSD: burned-in timestamp on grp "
              << osdGrp << ": " << call << " failed ret=" << ret << " (failure "
              << ts_retry_.failures() << "), retrying in " << ts_retry_.delay()
              << " s");
}

// The one place the timestamp region is released: a failed setup, exit() and
// the runtime switch-off, which used to hide the region and forget it, so
// each off/on cycle leaked a registered region into the OSD group. Same order
// as the privacy cover teardown: hide, unregister, destroy.
void OSD::destroyTimestampRegion() {
  if (ts_rgn_ == INVHANDLE)
    return;
  IMP_OSD_ShowRgn(ts_rgn_, osdGrp, 0);
  IMP_OSD_UnRegisterRgn(ts_rgn_, osdGrp);
  IMP_OSD_DestroyRgn(ts_rgn_);
  ts_rgn_ = INVHANDLE;
  ts_region_created_ = false;
}

#endif // OSD_BURN_TIMESTAMP

// -- lifecycle --------------------------------------------------------

OSD *OSD::createNew(_osd &osd, int osdGrp, int encChn, const char *parent) {
  return new OSD(osd, osdGrp, encChn, parent);
}

#if defined(OSD_BURN_TIMESTAMP) && defined(USE_OSD_FONT_LIBSCHRIFT)
OSD::~OSD() {
  shutdownTimestampFont();
}
#endif

void OSD::init() {
  int ret = IMP_Encoder_GetChnAttr(osdGrp, &channelAttributes);
  if (ret < 0)
    LOG_DEBUG("IMP_Encoder_GetChnAttr() == " << ret);

  stream_width = HAL_ENC_ATTR_WIDTH(channelAttributes);
  stream_height = HAL_ENC_ATTR_HEIGHT(channelAttributes);

#ifdef OSD_BURN_TIMESTAMP
  // Scale the burned-in timestamp glyphs to the stream resolution so the
  // overlay stays readable on both the main and sub streams.
  // Config override osd.burnin.scale (1-10) takes precedence; 0 = auto.
  // Capped at kBurninMaxScale --- higher scales may exceed the IPU OSD per-region
  // buffer limit (~32-64 KB depending on SoC).
  if (cfg && cfg->osd.burnin.scale > 0)
    ts_scale_ = std::clamp(cfg->osd.burnin.scale, 1, kBurninMaxScale);
  else
    ts_scale_ = std::clamp(stream_width / 480, 1, kBurninMaxScale);

#ifdef USE_OSD_FONT_LIBSCHRIFT
  initTimestampFont();
#endif
#endif

  // stream rotation from whichever stream we're attached to
  if (strcmp(parent, "stream0") == 0)
    stream_rotation = cfg->stream0.rotation;
  else if (strcmp(parent, "stream1") == 0)
    stream_rotation = cfg->stream1.rotation;

  // The sub stream (stream1) may suppress the burn-in timestamp via
  // osd.burnin.substream_disabled while the global osd.burnin.enabled
  // stays on for the main stream.
  is_substream_ = (strcmp(parent, "stream1") == 0);

  LOG_DEBUG("OSD: " << stream_width << "x" << stream_height
            << " rotation=" << stream_rotation);

  getIp(ip);
  gethostname(hostname, 64);
  loadElements();

  LOG_INFO("OSD: " << elements_.size() << " elements loaded, SEI + subtitle only");

  last_updated_second = -1;
  is_started = true;
}

int OSD::start() {
  is_started = true;
  return 0;
}

int OSD::exit() {
#ifdef OSD_BURN_TIMESTAMP
  // Tear down the burned-in timestamp region. IMPEncoder destroys the OSD
  // group before calling us, so unregister best-effort and always free the
  // region handle to avoid leaking it.
  destroyTimestampRegion();
#ifdef USE_OSD_FONT_LIBSCHRIFT
  shutdownTimestampFont();
#endif
#endif
  return 0;
}

// -- periodic update --------------------------------------------------

extern bool global_reload_osd;

void OSD::updateDisplayEverySecond(bool allow_burnin) {
  if (global_reload_osd) {
    global_reload_osd = false;
    loadElements();
  }

  current = time(nullptr);
  ltime = localtime(&current);

  if (ltime->tm_sec == last_updated_second)
    return; // already updated this second

  last_updated_second = ltime->tm_sec;

  // Always refresh gain for gain-type elements
  bool hasGain = false;
  for (auto &el : elements_) {
    if (el.type == "gain") { hasGain = true; break; }
  }
  if (hasGain)
    updateBrightnessText();

  updateElementText();

#ifdef OSD_BURN_TIMESTAMP
  // Burn the timestamp into the video via a hardware OSD region.
  // Runtime toggle via osd.burnin.enabled in prudynt.json.
  // osd.burnin.substream_disabled forces the overlay off on the sub stream
  // regardless of the global osd.burnin.enabled status.  Skipped entirely for
  // idle channels: their encoder is not running, but the element text above is
  // still refreshed so the SEI/overlay API stays current.
  if (allow_burnin) {
    bool burnin_enabled = cfg && cfg->osd.burnin.enabled &&
                          !(is_substream_ &&
                            cfg->osd.burnin.substream_disabled);
    if (burnin_enabled) {
      updateTimestampOverlay();
    } else {
      destroyTimestampRegion();
      ts_retry_.reset(); // switching it back on tries again at once
    }
  }
#endif
}

// -- SEI / subtitle output --------------------------------------------

std::string OSD::getSEIJson() {
  std::lock_guard<std::mutex> lock(stateMutex_);

  std::string json = "{\"v\":1,";
  {
    char buf[64];
    snprintf(buf, sizeof(buf), "\"sw\":%u,\"sh\":%u,\"rotation\":%d,",
             stream_width, stream_height, stream_rotation);
    json += buf;
  }
  json += "\"elements\":[";
  bool first = true;

  for (auto &el : elements_) {
    if (el.text.empty()) continue;

    int x = 0, y = 0;
    if (!el.position.empty()) {
      const char *comma = strchr(el.position.c_str(), ',');
      if (comma) {
        x = atoi(el.position.c_str());
        y = atoi(comma + 1);
      }
    }

    if (!first) json += ",";
    first = false;

    char buf[512];
    snprintf(buf, sizeof(buf),
             "{\"t\":\"%s\",\"text\":\"%s\",\"x\":%d,\"y\":%d}",
             el.type.c_str(), el.text.c_str(), x, y);
    json += buf;
  }

  json += "]}";
  return json;
}

std::string OSD::getPlaintextInfo() {
  std::lock_guard<std::mutex> lock(stateMutex_);

  std::string text;
  for (auto &el : elements_) {
    if (el.text.empty() || !el.in_subtitle) continue;
    text += el.name;
    text += ":";
    text += el.text;
    text += "\r\n";
  }
  return text;
}

// -- thread -----------------------------------------------------------

void *OSD::thread_entry(void *arg) {
  WorkerUtils::setCurrentThreadName("osd");
  LOG_DEBUG("start osd update thread.");
  global_osd_thread_signal = true;
  while (global_osd_thread_signal) {
    for (auto v : global_video) {
      if (v && v->imp_encoder && v->imp_encoder->osd) {
        if (v->imp_encoder->osd->is_started)
          v->imp_encoder->osd->updateDisplayEverySecond(v->active);
        else if (v->imp_encoder->osd->startup_delay_ticks)
          v->imp_encoder->osd->startup_delay_ticks--;
        else
          v->imp_encoder->osd->start();
      }
    }
    usleep(THREAD_SLEEP_US);
  }
  LOG_DEBUG("exit osd update thread.");
  return nullptr;
}
