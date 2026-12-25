// Image processing (rotation, alignment, resize) runs on every reading: optimized for speed
#pragma GCC optimize("O2")

#include "image.h"
#include "parallel.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifdef USE_ESP32
#include <esp_heap_caps.h>
#endif

namespace esphome::ai_on_the_edge {

static uint8_t *alloc_buffer(size_t size) {
#ifdef USE_ESP32
  auto *p = (uint8_t *) heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (p == nullptr)
    p = (uint8_t *) heap_caps_malloc(size, MALLOC_CAP_8BIT);
  return p;
#else
  return (uint8_t *) malloc(size);
#endif
}

static void free_buffer(uint8_t *p) {
#ifdef USE_ESP32
  heap_caps_free(p);
#else
  free(p);
#endif
}

// ---------------------------------------------------------------------------------------------
// RgbImage
// ---------------------------------------------------------------------------------------------

bool RgbImage::allocate(int width, int height) {
  size_t needed = (size_t) width * height * 3;
  if (!this->owned_ || this->capacity_ < needed) {
    this->release();
    this->data_ = alloc_buffer(needed);
    if (this->data_ == nullptr)
      return false;
    this->capacity_ = needed;
    this->owned_ = true;
  }
  this->width_ = width;
  this->height_ = height;
  return true;
}

void RgbImage::set_view(const uint8_t *data, int width, int height) {
  this->release();
  this->data_ = const_cast<uint8_t *>(data);
  this->width_ = width;
  this->height_ = height;
  this->owned_ = false;
}

void RgbImage::release() {
  if (this->owned_ && this->data_ != nullptr)
    free_buffer(this->data_);
  this->data_ = nullptr;
  this->capacity_ = 0;
  this->width_ = 0;
  this->height_ = 0;
  this->owned_ = false;
}

void RgbImage::fill(uint8_t value) {
  if (this->owned_)
    memset(this->data_, value, this->size());
}

void RgbImage::copy_from(const RgbImage &other) {
  if (!this->allocate(other.width(), other.height()))
    return;
  memcpy(this->data_, other.data(), other.size());
}

void RgbImage::set_pixel(int x, int y, uint8_t r, uint8_t g, uint8_t b) {
  if (!this->owned_ || x < 0 || y < 0 || x >= this->width_ || y >= this->height_)
    return;
  uint8_t *p = this->pixel(x, y);
  p[0] = r;
  p[1] = g;
  p[2] = b;
}

void RgbImage::draw_rect(int x, int y, int dx, int dy, uint8_t r, uint8_t g, uint8_t b, int thickness) {
  for (int t = 0; t < thickness; t++) {
    for (int px = x - t; px <= x + dx + t; px++) {
      this->set_pixel(px, y - t, r, g, b);
      this->set_pixel(px, y + dy + t, r, g, b);
    }
    for (int py = y - t; py <= y + dy + t; py++) {
      this->set_pixel(x - t, py, r, g, b);
      this->set_pixel(x + dx + t, py, r, g, b);
    }
  }
}

void RgbImage::draw_line(int x1, int y1, int x2, int y2, uint8_t r, uint8_t g, uint8_t b, int thickness) {
  int steps = std::max(std::abs(x2 - x1), std::abs(y2 - y1));
  int half = (thickness - 1) / 2;
  for (int i = 0; i <= steps; i++) {
    float f = steps == 0 ? 0.0f : (float) i / steps;
    int x = (int) lroundf(x1 + f * (x2 - x1));
    int y = (int) lroundf(y1 + f * (y2 - y1));
    for (int ox = -half; ox <= half; ox++)
      for (int oy = -half; oy <= half; oy++)
        this->set_pixel(x + ox, y + oy, r, g, b);
  }
}

void RgbImage::draw_ellipse(int cx, int cy, int radx, int rady, uint8_t r, uint8_t g, uint8_t b, int thickness) {
  int rad = std::max(radx, rady);
  float delta = 1.0f / (4.0f * (float) M_PI * (rad + thickness - 1));
  for (float a = 0; a <= 2 * (float) M_PI; a += delta) {
    for (int t = 0; t < thickness; t++) {
      int x = (int) (sinf(a) * (radx + t) + cx);
      int y = (int) (cosf(a) * (rady + t) + cy);
      this->set_pixel(x, y, r, g, b);
    }
  }
}

bool jpeg_dimensions(const uint8_t *data, size_t len, int *width, int *height) {
  if (len < 4 || data[0] != 0xFF || data[1] != 0xD8)
    return false;
  size_t i = 2;
  while (i + 9 < len) {
    if (data[i] != 0xFF) {
      i++;
      continue;
    }
    uint8_t marker = data[i + 1];
    if (marker == 0xFF) {
      i++;
      continue;
    }
    if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
      i += 2;
      continue;
    }
    size_t seg_len = ((size_t) data[i + 2] << 8) | data[i + 3];
    // SOF0..SOF15 except DHT (C4), JPG (C8) and DAC (CC)
    if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC) {
      *height = (data[i + 5] << 8) | data[i + 6];
      *width = (data[i + 7] << 8) | data[i + 8];
      // bounded, so that width * height * 3 cannot overflow and a bogus header is rejected
      return *width > 0 && *height > 0 && *width <= MAX_IMAGE_SIZE && *height <= MAX_IMAGE_SIZE;
    }
    i += 2 + seg_len;
  }
  return false;
}

// ---------------------------------------------------------------------------------------------
// Rotation / translation
// ---------------------------------------------------------------------------------------------

// Value of pixels whose source lies outside the image (gaps of a rotation or translation). Black, like
// the reference images rotated in the browser by the original firmware (upstream fix #4169): markers
// reaching into the gap would otherwise be matched against the opposite colour.
static constexpr uint8_t FILL_VALUE = 0;

void rotate_image(RgbImage &img, RgbImage &tmp, float angle, float cx, float cy, bool antialiasing, bool flip) {
  if (!img.valid() || img.data() == nullptr || (angle == 0.0f && !flip))
    return;
  int org_width = img.width();
  int org_height = img.height();
  float x_center = cx;
  float y_center = cy;
  float rad = angle / 180.0f * (float) M_PI;

  if (flip) {
    img.swap_dimensions();
    x_center = x_center - (org_width / 2) + (org_height / 2);
    y_center = y_center + (org_width / 2) - (org_height / 2);
  }
  const int width = img.width();
  const int height = img.height();
  if (!tmp.allocate(width, height))
    return;

  float m[2][3];
  m[0][0] = cosf(rad);
  m[0][1] = sinf(rad);
  m[0][2] = (1 - m[0][0]) * x_center - m[0][1] * y_center;
  m[1][0] = -m[0][1];
  m[1][1] = m[0][0];
  m[1][2] = m[0][1] * x_center + (1 - m[0][0]) * y_center;

  if (flip) {
    m[0][2] = m[0][2] + (org_width / 2) - (org_height / 2);
    m[1][2] = m[1][2] - (org_width / 2) + (org_height / 2);
  }

  const uint8_t *src = img.data();
  uint8_t *dst = tmp.data();

  // rows in blocks on both cores
  parallel_for(height, 16, [&](int y_begin, int y_end) {
    for (int y = y_begin; y < y_end; ++y) {
      for (int x = 0; x < width; ++x) {
        uint8_t *p_target = dst + 3 * ((size_t) y * width + x);
        if (!antialiasing) {
          int x_source = int(m[0][0] * x + m[0][1] * y) + int(m[0][2]);
          int y_source = int(m[1][0] * x + m[1][1] * y) + int(m[1][2]);
          if (x_source >= 0 && x_source < org_width && y_source >= 0 && y_source < org_height) {
            const uint8_t *p = src + 3 * ((size_t) y_source * org_width + x_source);
            p_target[0] = p[0];
            p_target[1] = p[1];
            p_target[2] = p[2];
          } else {
            p_target[0] = p_target[1] = p_target[2] = FILL_VALUE;
          }
        } else {
          float x_source = m[0][0] * x + m[0][1] * y + m[0][2];
          float y_source = m[1][0] * x + m[1][1] * y + m[1][2];
          // floor, not truncation: for -1 < source < 0 truncation gave weights outside 0..1 at the border
          int x1 = (int) floorf(x_source), x2 = x1 + 1;
          int y1 = (int) floorf(y_source), y2 = y1 + 1;
          if (x1 >= 0 && x2 < org_width && y1 >= 0 && y2 < org_height) {
            float fx = x2 - x_source, fy = y2 - y_source;
            float q_ul = fx * fy, q_ur = (1 - fx) * fy, q_ol = fx * (1 - fy), q_or = (1 - fx) * (1 - fy);
            const uint8_t *p_ul = src + 3 * ((size_t) y1 * org_width + x1);
            const uint8_t *p_ur = src + 3 * ((size_t) y1 * org_width + x2);
            const uint8_t *p_ol = src + 3 * ((size_t) y2 * org_width + x1);
            const uint8_t *p_or = src + 3 * ((size_t) y2 * org_width + x2);
            for (int c = 0; c < 3; c++) {
              const float v = p_ul[c] * q_ul + p_ur[c] * q_ur + p_ol[c] * q_ol + p_or[c] * q_or;
              p_target[c] = (uint8_t) (v <= 0 ? 0 : (v >= 255 ? 255 : v));
            }
          } else {
            p_target[0] = p_target[1] = p_target[2] = FILL_VALUE;
          }
        }
      }
    }
  });
  img.swap(tmp);  // the result is in tmp: exchange instead of copying the whole frame
}

void translate_image(RgbImage &img, RgbImage &tmp, int dx, int dy) {
  if (!img.valid() || img.data() == nullptr || (dx == 0 && dy == 0))
    return;
  const int width = img.width();
  const int height = img.height();
  if (!tmp.allocate(width, height))
    return;
  const uint8_t *src = img.data();
  uint8_t *dst = tmp.data();
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      uint8_t *p_target = dst + 3 * ((size_t) y * width + x);
      int xs = x - dx, ys = y - dy;
      if (xs >= 0 && xs < width && ys >= 0 && ys < height) {
        const uint8_t *p = src + 3 * ((size_t) ys * width + xs);
        p_target[0] = p[0];
        p_target[1] = p[1];
        p_target[2] = p[2];
      } else {
        p_target[0] = p_target[1] = p_target[2] = FILL_VALUE;
      }
    }
  }
  img.swap(tmp);  // the result is in tmp: exchange instead of copying the whole frame
}

// ---------------------------------------------------------------------------------------------
// Template matching / alignment
// ---------------------------------------------------------------------------------------------

static float similarity_sad(const RgbImage &img, const RgbImage &tpl, int start_x, int start_y) {
  uint64_t sum = 0;
  const int tw = tpl.width(), th = tpl.height();
  for (int y = 0; y < th; y++) {
    const uint8_t *po = img.pixel(start_x, start_y + y);
    const uint8_t *pt = tpl.pixel(0, y);
    for (int i = 0; i < tw * 3; i++) {
      int d = (int) pt[i] - (int) po[i];
      sum += (uint32_t) (d * d);
    }
  }
  return sqrtf((float) sum) / (float) (tw * th * 3);
}

bool find_template(const RgbImage &img, ReferenceMarker &marker, int search_x, int search_y, AlignmentAlgorithm algo,
                   float sad_criteria) {
  const RgbImage &tpl = marker.image;
  const int tw = tpl.width(), th = tpl.height();
  if (!tpl.valid() || tw > img.width() || th > img.height())
    return false;

  if (search_x <= 0)
    search_x = img.width();
  if (search_y <= 0)
    search_y = img.height();

  int x_start = std::max(marker.target_x - search_x, 0);
  int x_stop = std::min(marker.target_x + search_x, img.width() - tw);
  int y_start = std::max(marker.target_y - search_y, 0);
  int y_stop = std::min(marker.target_y + search_y, img.height() - th);

  if (algo == AlignmentAlgorithm::FAST && marker.fast_x > -1 && marker.fast_y > -1 &&
      marker.fast_x <= img.width() - tw && marker.fast_y <= img.height() - th) {
    float sad = similarity_sad(img, tpl, marker.fast_x, marker.fast_y);
    if (fabsf(sad - marker.fast_sad) <= sad_criteria) {
      marker.found_x = marker.fast_x;
      marker.found_y = marker.fast_y;
      return true;
    }
  }

  // Zero-mean normalized cross-correlation: independent of the brightness and contrast of the picture
  // (a marker cut from a brighter or darker picture than the current one is still found). The
  // original firmware compares the pixels directly (sum of squared differences); with a changed
  // exposure that prefers the brightest place in the search range instead of the marker.
  const int channels = (algo == AlignmentAlgorithm::DEFAULT) ? 1 : 3;
  const int64_t n = (int64_t) tw * th * channels;
  int64_t sum_t = 0, sum_t2 = 0;
  for (int ty = 0; ty < th; ty++) {
    const uint8_t *pt = tpl.pixel(0, ty);
    for (int tx = 0; tx < tw; tx++) {
      for (int c = 0; c < channels; c++) {
        const int v = pt[3 * tx + c];
        sum_t += v;
        sum_t2 += v * v;
      }
    }
  }
  const double var_t = (double) (n * sum_t2 - sum_t * sum_t);
  double best = -2.0;
  marker.found_x = marker.target_x;
  marker.found_y = marker.target_y;
  if (var_t <= 0)
    return false;  // a plain marker cannot be found

  // Sums of the picture (and of its squares) over every window from integral images of the search
  // region: per position only the products with the marker remain to be summed up.
  // Large search ranges (up to 200 px) would need megabytes: there the sums are taken directly.
  const int rw = x_stop - x_start + tw, rh = y_stop - y_start + th;
  // In PSRAM: malloc (std::vector) only takes the internal RAM, where an allocation failure aborts the
  // firmware. Without the memory the sums are taken directly (slower, same result).
  const size_t cells = (size_t) (rw + 1) * (rh + 1);
  struct Buffer {
    uint8_t *p;
    ~Buffer() { free_buffer(this->p); }
  };
  Buffer mem{(size_t) rw * rh <= 32768 ? alloc_buffer(cells * (sizeof(uint32_t) + sizeof(uint64_t))) : nullptr};
  const bool integral = mem.p != nullptr;  // at most 384 kB
  auto *int_s2 = reinterpret_cast<uint64_t *>(mem.p);  // 8 byte aligned first
  auto *int_s = reinterpret_cast<uint32_t *>(mem.p + cells * sizeof(uint64_t));
  if (integral) {
    std::fill(int_s, int_s + rw + 1, 0);  // first row
    std::fill(int_s2, int_s2 + rw + 1, 0);
    for (int y = 1; y <= rh; y++)  // first column
      int_s[(size_t) y * (rw + 1)] = int_s2[(size_t) y * (rw + 1)] = 0;
  }
  for (int y = 0; integral && y < rh; y++) {
    const uint8_t *po = img.pixel(x_start, y_start + y);
    uint32_t row = 0;
    uint64_t row2 = 0;
    for (int x = 0; x < rw; x++) {
      for (int c = 0; c < channels; c++) {
        const uint32_t v = po[3 * x + c];
        row += v;
        row2 += v * v;
      }
      const size_t i = (size_t) (y + 1) * (rw + 1) + x + 1;
      int_s[i] = int_s[i - rw - 1] + row;
      int_s2[i] = int_s2[i - rw - 1] + row2;
    }
  }
  auto box = [rw](const auto *in, int x, int y, int w, int h) {
    const size_t a = (size_t) y * (rw + 1) + x, b = (size_t) (y + h) * (rw + 1) + x;
    return (int64_t) in[b + w] - (int64_t) in[b] - (int64_t) in[a + w] + (int64_t) in[a];
  };

  for (int yo = y_start; yo <= y_stop; yo++) {
    for (int xo = x_start; xo <= x_stop; xo++) {
      int64_t sum_i, sum_i2;
      if (integral) {
        sum_i = box(int_s, xo - x_start, yo - y_start, tw, th);
        sum_i2 = box(int_s2, xo - x_start, yo - y_start, tw, th);
      } else {
        sum_i = sum_i2 = 0;
        for (int ty = 0; ty < th; ty++) {
          const uint8_t *po = img.pixel(xo, yo + ty);
          for (int tx = 0; tx < tw; tx++) {
            for (int c = 0; c < channels; c++) {
              const uint32_t v = po[3 * tx + c];
              sum_i += v;
              sum_i2 += v * v;
            }
          }
        }
      }
      const double var_i = (double) (n * sum_i2 - sum_i * sum_i);
      if (var_i <= 0)
        continue;
      int64_t sum_it = 0;
      for (int ty = 0; ty < th; ty++) {
        const uint8_t *po = img.pixel(xo, yo + ty);
        const uint8_t *pt = tpl.pixel(0, ty);
        uint32_t sit = 0;  // one row: no overflow (tw <= 128)
        if (channels == 1) {
          for (int tx = 0; tx < tw; tx++)
            sit += (uint32_t) po[3 * tx] * pt[3 * tx];
        } else {
          for (int i = 0; i < tw * 3; i++)
            sit += (uint32_t) po[i] * pt[i];
        }
        sum_it += sit;
      }
      const double score = (double) (n * sum_it - sum_i * sum_t) / sqrt(var_i * var_t);
      // the nearest of equally good places: prefer the target position
      if (score > best + 1e-9 || (fabs(score - best) <= 1e-9 &&
                                  abs(xo - marker.target_x) + abs(yo - marker.target_y) <
                                      abs(marker.found_x - marker.target_x) + abs(marker.found_y - marker.target_y))) {
        best = score;
        marker.found_x = xo;
        marker.found_y = yo;
      }
    }
  }
  marker.score = (float) best;

  if (algo == AlignmentAlgorithm::FAST) {
    marker.fast_x = marker.found_x;
    marker.fast_y = marker.found_y;
    marker.fast_sad = similarity_sad(img, tpl, marker.found_x, marker.found_y);
  }
  return false;
}

AlignmentResult align_image(RgbImage &img, RgbImage &tmp, ReferenceMarker &ref0, ReferenceMarker &ref1, int search_x,
                            int search_y, AlignmentAlgorithm algo, bool antialiasing) {
  AlignmentResult res;
  bool similar0 = find_template(img, ref0, search_x, search_y, algo);
  bool similar1 = find_template(img, ref1, search_x, search_y, algo);
  res.fast_hit = similar0 && similar1;

  res.dx = ref0.target_x - ref0.found_x;
  res.dy = ref0.target_y - ref0.found_y;

  int r0_x = ref0.target_x, r0_y = ref0.target_y;
  int r1_x = ref1.target_x, r1_y = ref1.target_y;

  float w_org = atan2f((float) (ref1.found_y - ref0.found_y), (float) (ref1.found_x - ref0.found_x));
  float w_ist = atan2f((float) (r1_y - r0_y), (float) (r1_x - r0_x));
  res.angle = (w_ist - w_org) * 180.0f / (float) M_PI;

  translate_image(img, tmp, res.dx, res.dy);
  rotate_image(img, tmp, res.angle, (float) ref0.target_x, (float) ref0.target_y, antialiasing);
  return res;
}

// ---------------------------------------------------------------------------------------------
// Resampling (separable filter, matches stbir_resize_uint8 defaults: Mitchell for downsampling,
// Catmull-Rom for upsampling, clamped edges)
// ---------------------------------------------------------------------------------------------

static float filter_mitchell(float x) {
  x = fabsf(x);
  if (x < 1.0f)
    return (16.0f + x * x * (21.0f * x - 36.0f)) / 18.0f;
  if (x < 2.0f)
    return (32.0f + x * (-60.0f + x * (36.0f - 7.0f * x))) / 18.0f;
  return 0.0f;
}

static float filter_catmullrom(float x) {
  x = fabsf(x);
  if (x < 1.0f)
    return 1.0f - x * x * (2.5f - 1.5f * x);
  if (x < 2.0f)
    return 2.0f - x * (4.0f + x * (0.5f * x - 2.5f));
  return 0.0f;
}

struct Contributor {
  int first;
  std::vector<float> weights;
};

static void compute_contributors(int in_size, int out_size, std::vector<Contributor> &out) {
  out.resize(out_size);
  const float scale = (float) out_size / (float) in_size;
  const bool down = scale < 1.0f;
  const float support = down ? 2.0f / scale : 2.0f;
  for (int i = 0; i < out_size; i++) {
    float center = ((float) i + 0.5f) / scale;  // in source pixel coordinates (pixel centers at j + 0.5)
    int first = (int) floorf(center - support);
    int last = (int) ceilf(center + support);
    Contributor &c = out[i];
    c.first = first;
    c.weights.clear();
    float total = 0;
    for (int j = first; j <= last; j++) {
      float dist = ((float) j + 0.5f) - center;
      float w = down ? filter_mitchell(dist * scale) : filter_catmullrom(dist);
      c.weights.push_back(w);
      total += w;
    }
    if (total != 0) {
      for (auto &w : c.weights)
        w /= total;
    }
  }
}

// Scratch buffer of the horizontal pass, reused for all ROIs (PSRAM on the ESP32, only grows).
// Only the processing task resizes, so it needs no lock.
static float *resize_scratch(size_t floats) {
  static float *buf = nullptr;
  static size_t capacity = 0;
  if (floats > capacity) {
    free_buffer((uint8_t *) buf);
    buf = (float *) alloc_buffer(floats * sizeof(float));
    capacity = buf != nullptr ? floats : 0;
  }
  return buf;
}

bool cut_and_resize(const RgbImage &src, int x, int y, int w, int h, RgbImage &dst) {
  if (!src.valid() || dst.data() == nullptr || w <= 0 || h <= 0)
    return false;
  const int ow = dst.width(), oh = dst.height();
  const int sw = src.width(), shgt = src.height();

  std::vector<Contributor> cx, cy;
  compute_contributors(w, ow, cx);
  compute_contributors(h, oh, cy);

  // horizontal pass: h rows x ow columns
  float *tmp = resize_scratch((size_t) h * ow * 3);
  if (tmp == nullptr)
    return false;
  for (int row = 0; row < h; row++) {
    const int sy = row + y;
    const bool row_outside = sy < 0 || sy >= shgt;
    for (int i = 0; i < ow; i++) {
      const Contributor &c = cx[i];
      float acc[3] = {0, 0, 0};
      for (size_t k = 0; k < c.weights.size(); k++) {
        // clamp to the ROI (edge mode clamp), outside of the image: white
        const int sx = std::min(std::max(c.first + (int) k, 0), w - 1) + x;
        const float wk = c.weights[k];
        if (row_outside || sx < 0 || sx >= sw) {
          acc[0] += wk * 255.0f;
          acc[1] += wk * 255.0f;
          acc[2] += wk * 255.0f;
        } else {
          const uint8_t *p = src.pixel(sx, sy);
          acc[0] += wk * p[0];
          acc[1] += wk * p[1];
          acc[2] += wk * p[2];
        }
      }
      float *t = &tmp[3 * ((size_t) row * ow + i)];
      t[0] = acc[0];
      t[1] = acc[1];
      t[2] = acc[2];
    }
  }

  // vertical pass
  uint8_t *out = dst.data();
  for (int j = 0; j < oh; j++) {
    const Contributor &c = cy[j];
    for (int i = 0; i < ow; i++) {
      float acc[3] = {0, 0, 0};
      for (size_t k = 0; k < c.weights.size(); k++) {
        int sy = std::min(std::max(c.first + (int) k, 0), h - 1);
        const float *t = &tmp[3 * ((size_t) sy * ow + i)];
        for (int ch = 0; ch < 3; ch++)
          acc[ch] += c.weights[k] * t[ch];
      }
      uint8_t *p = out + 3 * ((size_t) j * ow + i);
      for (int ch = 0; ch < 3; ch++) {
        float v = acc[ch] + 0.5f;
        p[ch] = (uint8_t) (v < 0 ? 0 : (v > 255 ? 255 : v));
      }
    }
  }
  return true;
}

}  // namespace esphome::ai_on_the_edge
