#include "platform/gdi_compat.h"
#include "platform/winuser_compat.h"

#include <SDL3_ttf/SDL_ttf.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>

#include "platform/legacy_io.h"


enum ObjectKind {
  OBJECT_BITMAP = 0x424d,
  OBJECT_PALETTE = 0x504c,
  OBJECT_FONT = 0x464e,
  OBJECT_BRUSH = 0x4252,
  OBJECT_PEN = 0x504e,
  OBJECT_REGION = 0x5247
};

typedef struct ObjectHeader { int kind; } ObjectHeader;

struct ShandalarBitmap {
  ObjectHeader header;
  unsigned int dc_references;
  int delete_pending;
  int width;
  int height;
  int pitch;
  int bits_per_pixel;
  int top_down;
  unsigned char *pixels;
  int owns_pixels;
  PALETTEENTRY color_table[256];
  int has_color_table;
  unsigned int color_table_revision;
};

struct ShandalarPalette {
  ObjectHeader header;
  PALETTEENTRY entries[256];
  unsigned int revision;
};

struct ShandalarFont {
  ObjectHeader header;
  TTF_Font *font;
  unsigned int dc_references;
  int delete_pending;
  int size;
  double font_size_to_cell_height;
  unsigned int units_per_em;
  unsigned int cell_height_units;
  LOGFONTA description;
};

typedef struct DCState {
  HBITMAP bitmap;
  HPALETTE palette;
  HFONT font;
  COLORREF text_color;
  COLORREF background_color;
  int background_mode;
  UINT text_align;
  int cursor_x;
  int cursor_y;
  HPEN pen;
  HBRUSH brush;
  int map_mode;
  int window_ext_x;
  int window_ext_y;
  int viewport_ext_x;
  int viewport_ext_y;
  int window_org_x;
  int window_org_y;
  int viewport_org_x;
  int viewport_org_y;
  int has_clip;
  RECT clip;
} DCState;

typedef struct PaintObject {
  ObjectHeader header;
  COLORREF color;
  int is_null;
  int style;
  int width;
  int hatch;
} PaintObject;

static PaintObject g_stock_white_brush = {{OBJECT_BRUSH}, RGB(255, 255, 255), 0, 0, 1, 0};
static PaintObject g_stock_light_gray_brush = {{OBJECT_BRUSH}, RGB(192, 192, 192), 0, 0, 1, 0};
static PaintObject g_stock_gray_brush = {{OBJECT_BRUSH}, RGB(128, 128, 128), 0, 0, 1, 0};
static PaintObject g_stock_dark_gray_brush = {{OBJECT_BRUSH}, RGB(64, 64, 64), 0, 0, 1, 0};
static PaintObject g_stock_black_brush = {{OBJECT_BRUSH}, RGB(0, 0, 0), 0, 0, 1, 0};
static PaintObject g_stock_null_brush = {{OBJECT_BRUSH}, RGB(0, 0, 0), 1, 0, 1, 0};
static PaintObject g_stock_white_pen = {{OBJECT_PEN}, RGB(255, 255, 255), 0, 0, 1, 0};
static PaintObject g_stock_black_pen = {{OBJECT_PEN}, RGB(0, 0, 0), 0, 0, 1, 0};
static PaintObject g_stock_null_pen = {{OBJECT_PEN}, RGB(0, 0, 0), 1, 0, 1, 0};

typedef struct CompatRegion {
  ObjectHeader header;
  RECT rect;
} CompatRegion;

struct ShandalarDC {
  HBITMAP bitmap;
  HPALETTE palette;
  int is_screen_dc;
  HFONT font;
  COLORREF text_color;
  COLORREF background_color;
  int background_mode;
  UINT text_align;
  int cursor_x;
  int cursor_y;
  HPEN pen;
  HBRUSH brush;
  int map_mode;
  int window_ext_x;
  int window_ext_y;
  int viewport_ext_x;
  int viewport_ext_y;
  int window_org_x;
  int window_org_y;
  int viewport_org_x;
  int viewport_org_y;
  int device_org_x;
  int device_org_y;
  int has_clip;
  RECT clip;
  DCState saved[16];
  int saved_count;
};

static char g_font_root[512];
static char g_module_path[1024] = ".\\shandalar.exe";
static double g_font_device_scale = 1.0;
static HFONT g_default_gui_font;

static HFONT open_font(const LOGFONTA *description);

static void destroy_bitmap(HBITMAP bitmap)
{
  if (!bitmap)
    return;
  if (bitmap->owns_pixels)
    free(bitmap->pixels);
  free(bitmap);
}

static void reference_bitmap(HBITMAP bitmap)
{
  if (bitmap)
    ++bitmap->dc_references;
}

static void release_bitmap(HBITMAP bitmap)
{
  if (!bitmap || !bitmap->dc_references)
    return;
  --bitmap->dc_references;
  if (!bitmap->dc_references && bitmap->delete_pending)
    destroy_bitmap(bitmap);
}

static void destroy_font(HFONT font)
{
  if (!font)
    return;
  TTF_CloseFont(font->font);
  free(font);
}

static void reference_font(HFONT font)
{
  if (font)
    ++font->dc_references;
}

static void release_font(HFONT font)
{
  if (!font || !font->dc_references)
    return;
  --font->dc_references;
  if (!font->dc_references && font->delete_pending &&
      font != g_default_gui_font)
    destroy_font(font);
}

static unsigned int read_be16(const unsigned char *data)
{
  return ((unsigned int)data[0] << 8) | data[1];
}

static unsigned int read_be32(const unsigned char *data)
{
  return ((unsigned int)data[0] << 24) |
         ((unsigned int)data[1] << 16) |
         ((unsigned int)data[2] << 8) |
         data[3];
}

/*
 * GDI's tmInternalLeading for a TrueType font is the cell height minus the
 * em height. SDL_ttf exposes the cell metrics but not the em square, so read
 * the small amount of sfnt metadata needed to reproduce that value.
 */
static void load_font_design_metrics(struct ShandalarFont *font, const char *path)
{
  unsigned char *data;
  size_t size;
  unsigned int table_count;
  unsigned int table_index;
  unsigned int head_offset = 0;
  unsigned int os2_offset = 0;

  if (!font || !path)
    return;
  data = (unsigned char *)SDL_LoadFile(path, &size);
  if (!data || size < 12)
    goto done;
  table_count = read_be16(data + 4);
  if (table_count > (size - 12) / 16)
    goto done;
  for (table_index = 0; table_index < table_count; ++table_index) {
    const unsigned char *record = data + 12 + table_index * 16;
    unsigned int offset = read_be32(record + 8);
    unsigned int length = read_be32(record + 12);
    if (offset > size || length > size - offset)
      continue;
    if (memcmp(record, "head", 4) == 0 && length >= 20)
      head_offset = offset;
    else if (memcmp(record, "OS/2", 4) == 0 && length >= 78)
      os2_offset = offset;
  }
  if (head_offset && os2_offset) {
    unsigned int units_per_em = read_be16(data + head_offset + 18);
    unsigned int win_ascent = read_be16(data + os2_offset + 74);
    unsigned int win_descent = read_be16(data + os2_offset + 76);
    if (units_per_em && win_ascent + win_descent >= units_per_em) {
      font->units_per_em = units_per_em;
      font->cell_height_units = win_ascent + win_descent;
    }
  }
done:
  SDL_free(data);
}

static unsigned int cp1252_codepoint(unsigned char ch)
{
  static const unsigned short map[32] = {
    0x20ac, 0x0081, 0x201a, 0x0192, 0x201e, 0x2026, 0x2020, 0x2021,
    0x02c6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008d, 0x017d, 0x008f,
    0x0090, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014,
    0x02dc, 0x2122, 0x0161, 0x203a, 0x0153, 0x009d, 0x017e, 0x0178
  };
  if (ch >= 0x80 && ch <= 0x9f)
    return map[ch - 0x80];
  return ch;
}

static int utf8_length_for_codepoint(unsigned int codepoint)
{
  if (codepoint < 0x80)
    return 1;
  if (codepoint < 0x800)
    return 2;
  if (codepoint < 0x10000)
    return 3;
  return 4;
}

static char *utf8_from_windows_text(LPCSTR text, int length, int *out_length)
{
  int i;
  int needed = 0;
  int pos = 0;
  char *utf8;
  if (!text)
    return NULL;
  if (length < 0)
    length = (int)strlen(text);
  for (i = 0; i < length; ++i)
    needed += utf8_length_for_codepoint(cp1252_codepoint((unsigned char)text[i]));
  utf8 = (char *)malloc((size_t)needed + 1);
  if (!utf8)
    return NULL;
  for (i = 0; i < length; ++i) {
    unsigned int cp = cp1252_codepoint((unsigned char)text[i]);
    if (cp < 0x80) {
      utf8[pos++] = (char)cp;
    } else if (cp < 0x800) {
      utf8[pos++] = (char)(0xc0 | (cp >> 6));
      utf8[pos++] = (char)(0x80 | (cp & 0x3f));
    } else if (cp < 0x10000) {
      utf8[pos++] = (char)(0xe0 | (cp >> 12));
      utf8[pos++] = (char)(0x80 | ((cp >> 6) & 0x3f));
      utf8[pos++] = (char)(0x80 | (cp & 0x3f));
    } else {
      utf8[pos++] = (char)(0xf0 | (cp >> 18));
      utf8[pos++] = (char)(0x80 | ((cp >> 12) & 0x3f));
      utf8[pos++] = (char)(0x80 | ((cp >> 6) & 0x3f));
      utf8[pos++] = (char)(0x80 | (cp & 0x3f));
    }
  }
  utf8[pos] = '\0';
  if (out_length)
    *out_length = pos;
  return utf8;
}

#define COLOR_CACHE_BITS 12
#define COLOR_CACHE_SIZE (1u << COLOR_CACHE_BITS)
#define COLOR_CACHE_MASK (COLOR_CACHE_SIZE - 1)
static struct {
  COLORREF color;
  const PALETTEENTRY *colors;
  unsigned int colors_revision;
  unsigned char index;
} g_color_cache[COLOR_CACHE_SIZE];
static HPALETTE g_realized_palette;

static HPALETTE effective_palette(HDC dc)
{
  return dc && dc->palette ? dc->palette : g_realized_palette;
}

static const PALETTEENTRY *effective_bitmap_colors(HDC dc)
{
  if (dc && dc->bitmap && dc->bitmap->bits_per_pixel == 8 &&
      dc->bitmap->has_color_table)
    return dc->bitmap->color_table;
  return effective_palette(dc) ? effective_palette(dc)->entries : NULL;
}

static unsigned int effective_bitmap_colors_revision(HDC dc)
{
  HPALETTE palette;
  if (dc && dc->bitmap && dc->bitmap->bits_per_pixel == 8 &&
      dc->bitmap->has_color_table)
    return dc->bitmap->color_table_revision;
  palette = effective_palette(dc);
  return palette ? palette->revision : 0;
}

static unsigned char color_to_index_with_colors(COLORREF color,
                                                const PALETTEENTRY *entries,
                                                unsigned int entries_revision)
{
  unsigned int i;
  unsigned int slot;
  unsigned int best = 0;
  unsigned int best_distance = UINT32_MAX;
  int r;
  int g;
  int b;

  if ((color & 0xff000000u) == 0x01000000u)
    return (unsigned char)(color & 0xffu);
  color &= 0x00ffffffu;

  /* Hash all 24 RGB bits; the old hash used only part of red and green. */
  slot = (color * 2654435761u) >> (32 - COLOR_CACHE_BITS);
  if (g_color_cache[slot].color == color &&
      g_color_cache[slot].colors == entries &&
      g_color_cache[slot].colors_revision == entries_revision)
    return g_color_cache[slot].index;

  r = color & 0xff;
  g = (color >> 8) & 0xff;
  b = (color >> 16) & 0xff;
  if (!entries)
    return (unsigned char)((r + g + b) / 3);

  for (i = 0; i < 256; ++i) {
    int dr = r - entries[i].peRed;
    int dg = g - entries[i].peGreen;
    int db = b - entries[i].peBlue;
    unsigned int distance = (unsigned int)(dr * dr + dg * dg + db * db);
    if (distance < best_distance) {
      best_distance = distance;
      best = i;
    }
  }
  g_color_cache[slot].color = color;
  g_color_cache[slot].colors = entries;
  g_color_cache[slot].colors_revision = entries_revision;
  g_color_cache[slot].index = (unsigned char)best;
  return (unsigned char)best;
}

static unsigned char color_to_index(HDC dc, COLORREF color)
{
  if ((color & 0xff000000u) == 0x01000000u)
    return (unsigned char)(color & 0xffu);
  return color_to_index_with_colors(color, effective_bitmap_colors(dc),
                                    effective_bitmap_colors_revision(dc));
}

static void apply_rop(unsigned char *dst, unsigned char src, DWORD rop);

static unsigned char *pixel_at(HBITMAP bitmap, int x, int y)
{
  int row;
  if (!bitmap || x < 0 || y < 0 || x >= bitmap->width || y >= bitmap->height)
    return NULL;
  row = bitmap->top_down ? y : bitmap->height - 1 - y;
  return bitmap->pixels + row * bitmap->pitch + x * (bitmap->bits_per_pixel / 8);
}

static int is_true_color_bitmap(HBITMAP bitmap)
{
  return bitmap && (bitmap->bits_per_pixel == 24 || bitmap->bits_per_pixel == 32);
}

static COLORREF read_pixel_color(HDC dc, int x, int y)
{
  const PALETTEENTRY *entries;
  unsigned char *pixel = dc && dc->bitmap ? pixel_at(dc->bitmap, x, y) : NULL;
  if (!pixel)
    return UINT32_MAX;
  if (is_true_color_bitmap(dc->bitmap))
    return RGB(pixel[2], pixel[1], pixel[0]);
  entries = effective_bitmap_colors(dc);
  if (entries) {
    const PALETTEENTRY *entry = &entries[*pixel];
    return RGB(entry->peRed, entry->peGreen, entry->peBlue);
  }
  return RGB(*pixel, *pixel, *pixel);
}

static COLORREF resolve_color(HDC dc, COLORREF color)
{
  HPALETTE palette = effective_palette(dc);
  if ((color & 0xff000000u) == 0x01000000u && palette) {
    PALETTEENTRY *entry = &palette->entries[color & 0xff];
    return RGB(entry->peRed, entry->peGreen, entry->peBlue);
  }
  return color & 0x00ffffffu;
}

static void write_pixel_color(HDC dc, int x, int y, COLORREF color, DWORD rop)
{
  unsigned char *pixel = dc && dc->bitmap ? pixel_at(dc->bitmap, x, y) : NULL;
  if (dc && dc->has_clip &&
      (x < dc->clip.left || x >= dc->clip.right || y < dc->clip.top || y >= dc->clip.bottom))
    return;
  if (!pixel)
    return;
  if (is_true_color_bitmap(dc->bitmap)) {
    unsigned char bgr[3] = {
      (unsigned char)((color >> 16) & 0xff),
      (unsigned char)((color >> 8) & 0xff),
      (unsigned char)(color & 0xff)
    };
    int i;
    for (i = 0; i < 3; ++i)
      apply_rop(&pixel[i], bgr[i], rop);
    if (dc->bitmap->bits_per_pixel == 32)
      pixel[3] = 0xff;
  } else {
    apply_rop(pixel, color_to_index(dc, color), rop);
  }
}

HDC CreateCompatibleDC(HDC unused)
{
  HDC dc = (HDC)calloc(1, sizeof(*dc));
  if (dc) {
    dc->text_color = RGB(0, 0, 0);
    dc->background_color = PALETTEINDEX(0);
    dc->background_mode = OPAQUE;
    dc->font = (HFONT)GetStockObject(SYSTEM_FONT);
    reference_font(dc->font);
    dc->pen = (HPEN)GetStockObject(BLACK_PEN);
    dc->brush = (HBRUSH)GetStockObject(WHITE_BRUSH);
    dc->window_ext_x = dc->viewport_ext_x = 1;
    dc->window_ext_y = dc->viewport_ext_y = 1;
  }
  return dc;
}

static int map_x(HDC dc, int x)
{
  if (!dc)
    return x;
  if (dc->map_mode == MM_TEXT)
    return dc->device_org_x + dc->viewport_org_x + x - dc->window_org_x;
  return dc->device_org_x + dc->viewport_org_x +
         (x - dc->window_org_x) * dc->viewport_ext_x / dc->window_ext_x;
}

static int map_y(HDC dc, int y)
{
  if (!dc)
    return y;
  if (dc->map_mode == MM_TEXT)
    return dc->device_org_y + dc->viewport_org_y + y - dc->window_org_y;
  return dc->device_org_y + dc->viewport_org_y +
         (y - dc->window_org_y) * dc->viewport_ext_y / dc->window_ext_y;
}

static double device_scale_x(HDC dc)
{
  if (!dc || dc->map_mode == MM_TEXT || !dc->window_ext_x)
    return 1.0;
  return fabs((double)dc->viewport_ext_x / (double)dc->window_ext_x);
}

static double device_scale_y(HDC dc)
{
  if (!dc || dc->map_mode == MM_TEXT || !dc->window_ext_y)
    return 1.0;
  return fabs((double)dc->viewport_ext_y / (double)dc->window_ext_y);
}

static int logical_from_device(int value, double scale)
{
  if (scale <= 0.0)
    return value;
  return (int)lround((double)value / scale);
}

static void prepare_font_for_dc(HDC dc)
{
  float device_size;
  if (!dc || !dc->font || !dc->font->font)
    return;
  device_size = (float)((double)dc->font->size * dc->font->font_size_to_cell_height *
                        device_scale_y(dc) * g_font_device_scale);
  if (device_size < 1.0f)
    device_size = 1.0f;
  /*
   * Keep the SDL_ttf font at the last device size used for this HFONT.  Every
   * GDI text entry point prepares the font before touching SDL_ttf, so
   * restoring its construction size afterward only forces the next call to
   * resize it again.  SDL_ttf rebuilds size-specific glyph state when that
   * happens, which is especially costly for the measure/shadow/foreground
   * sequence used by full-card drawing.
   */
  if (fabsf(TTF_GetFontSize(dc->font->font) - device_size) > 0.01f)
    TTF_SetFontSize(dc->font->font, device_size);
}

HDC WINAPI shandalar_GetDC(HWND window)
{
  extern HDC shandalar_window_backing_dc(HWND window);
  HDC window_dc = shandalar_window_backing_dc(window);
  if (window_dc)
    return window_dc;
  return CreateCompatibleDC(NULL);
}

int ReleaseDC(HWND window, HDC dc)
{
  extern HDC shandalar_window_backing_dc(HWND window);
  extern void shandalar_window_backing_dc_changed(HWND window, HDC dc);
  if (window && dc == shandalar_window_backing_dc(window)) {
    shandalar_window_backing_dc_changed(window, dc);
    return 1;
  }
  return DeleteDC(dc);
}

BOOL DeleteDC(HDC dc)
{
  int saved_index;
  if (!dc)
    return FALSE;
  release_bitmap(dc->bitmap);
  release_font(dc->font);
  for (saved_index = 0; saved_index < dc->saved_count; ++saved_index) {
    release_bitmap(dc->saved[saved_index].bitmap);
    release_font(dc->saved[saved_index].font);
  }
  free(dc);
  return TRUE;
}

HBITMAP CreateDIBSection(HDC dc, const BITMAPINFO *info, UINT usage, void **bits, HANDLE section, DWORD offset)
{
  HBITMAP bitmap;
  int bytes_per_pixel;
  (void)section; (void)offset;
  if (!info || !bits)
    return NULL;
  bitmap = (HBITMAP)calloc(1, sizeof(*bitmap));
  if (!bitmap)
    return NULL;
  bitmap->header.kind = OBJECT_BITMAP;
  bitmap->width = info->bmiHeader.biWidth;
  bitmap->height = abs(info->bmiHeader.biHeight);
  bitmap->top_down = info->bmiHeader.biHeight < 0;
  bitmap->bits_per_pixel = info->bmiHeader.biBitCount;
  bytes_per_pixel = bitmap->bits_per_pixel / 8;
  if (bytes_per_pixel < 1)
    bytes_per_pixel = 1;
  bitmap->pitch = (bitmap->width * bytes_per_pixel + 3) & ~3;
  bitmap->pixels = (unsigned char *)calloc((size_t)bitmap->pitch, (size_t)bitmap->height);
  bitmap->owns_pixels = 1;
  if (!bitmap->pixels) {
    free(bitmap);
    return NULL;
  }
  if (bitmap->bits_per_pixel == 8) {
    unsigned int i;
    unsigned int count = info->bmiHeader.biClrUsed;
    if (count > 256)
      count = 256;
    if (usage == DIB_RGB_COLORS && count > 0) {
      for (i = 0; i < count; ++i) {
        bitmap->color_table[i].peRed = info->bmiColors[i].rgbRed;
        bitmap->color_table[i].peGreen = info->bmiColors[i].rgbGreen;
        bitmap->color_table[i].peBlue = info->bmiColors[i].rgbBlue;
        bitmap->color_table[i].peFlags = 0;
      }
      bitmap->has_color_table = 1;
      bitmap->color_table_revision = 1;
    }
  }
  *bits = bitmap->pixels;
  return bitmap;
}

HBITMAP CreateBitmap(int width, int height, UINT planes, UINT bits_per_pixel, const void *bits)
{
  BITMAPINFO info;
  HBITMAP bitmap;
  void *pixels;
  size_t size;
  memset(&info, 0, sizeof(info));
  info.bmiHeader.biWidth = width;
  info.bmiHeader.biHeight = height;
  info.bmiHeader.biBitCount = (WORD)(planes * bits_per_pixel);
  bitmap = CreateDIBSection(NULL, &info, 0, &pixels, NULL, 0);
  if (bitmap && bits) {
    size = (size_t)bitmap->pitch * (size_t)bitmap->height;
    memcpy(pixels, bits, size);
  }
  return bitmap;
}

HBITMAP CreateCompatibleBitmap(HDC dc, int width, int height)
{
  UINT bits_per_pixel = 8;
  if (dc && dc->bitmap && dc->bitmap->bits_per_pixel > 0)
    bits_per_pixel = (UINT)dc->bitmap->bits_per_pixel;
  return CreateBitmap(width, height, 1, bits_per_pixel, NULL);
}

HGDIOBJ SelectObject(HDC dc, HGDIOBJ object)
{
  ObjectHeader *header = (ObjectHeader *)object;
  HGDIOBJ previous = NULL;
  if (!dc || !header)
    return NULL;
  switch (header->kind) {
  case OBJECT_BITMAP:
    previous = dc->bitmap;
    if (previous != object) {
      /* If this release destroys a DeleteObject'd bitmap (pending + last
       * ref), don't hand the now-dangling handle back: real GDI would
       * return a dead-but-harmless handle and fail a later re-select
       * gracefully, but our handles are raw pointers, so NULL is the
       * fail-closed equivalent. */
      int previous_doomed = previous != NULL && ((HBITMAP)previous)->delete_pending &&
                            ((HBITMAP)previous)->dc_references == 1;
      reference_bitmap((HBITMAP)object);
      dc->bitmap = (HBITMAP)object;
      release_bitmap((HBITMAP)previous);
      if (previous_doomed) {
        previous = NULL;
      }
    }
    break;
  case OBJECT_FONT:
    previous = dc->font;
    if (previous != (HFONT)object) {
      int previous_doomed = previous != NULL && ((HFONT)previous)->delete_pending &&
                            ((HFONT)previous)->dc_references == 1;
      reference_font((HFONT)object);
      dc->font = (HFONT)object;
      release_font((HFONT)previous);
      if (previous_doomed) {
        previous = NULL;
      }
    }
    break;
  case OBJECT_PEN: previous = dc->pen; dc->pen = (HPEN)object; break;
  case OBJECT_BRUSH: previous = dc->brush; dc->brush = (HBRUSH)object; break;
  default: break;
  }
  return previous;
}

BOOL DeleteObject(HGDIOBJ object)
{
  ObjectHeader *header = (ObjectHeader *)object;
  if (!header)
    return FALSE;
  if (object == (HGDIOBJ)g_default_gui_font)
    return TRUE;
  if (object == (HGDIOBJ)&g_stock_white_brush ||
      object == (HGDIOBJ)&g_stock_light_gray_brush ||
      object == (HGDIOBJ)&g_stock_gray_brush ||
      object == (HGDIOBJ)&g_stock_dark_gray_brush ||
      object == (HGDIOBJ)&g_stock_black_brush ||
      object == (HGDIOBJ)&g_stock_null_brush ||
      object == (HGDIOBJ)&g_stock_white_pen ||
      object == (HGDIOBJ)&g_stock_black_pen ||
      object == (HGDIOBJ)&g_stock_null_pen)
    return TRUE;
  if (header->kind == OBJECT_BITMAP) {
    HBITMAP bitmap = (HBITMAP)object;
    if (bitmap->dc_references) {
      bitmap->delete_pending = 1;
      return TRUE;
    }
    destroy_bitmap(bitmap);
    return TRUE;
  } else if (header->kind == OBJECT_FONT) {
    HFONT font = (HFONT)object;
    /*
     * Win32 does not destroy a GDI object while it is selected into a DC.
     * Several legacy controls rely on that rule: they delete a temporary
     * font before their persistent window DC is torn down.  Closing the
     * TTF_Font here left those DCs pointing into SDL_ttf's freed glyph cache,
     * and a nested UI paint could then corrupt that cache.  Defer destruction
     * until the last current or saved DC selection releases the font.
     */
    if (font->dc_references) {
      font->delete_pending = 1;
      return TRUE;
    }
    destroy_font(font);
    return TRUE;
  } else if (header->kind == OBJECT_PALETTE && (HPALETTE)object == g_realized_palette) {
    g_realized_palette = NULL;
  }
  free(object);
  return TRUE;
}

int WINAPI shandalar_GetObjectA(HGDIOBJ object, int size, void *out)
{
  ObjectHeader *header = (ObjectHeader *)object;
  if (!header || !out)
    return 0;
  if (header->kind == OBJECT_BITMAP && size >= (int)sizeof(BITMAP)) {
    HBITMAP bitmap = (HBITMAP)object;
    if (size >= (int)sizeof(DIBSECTION)) {
      DIBSECTION *result = (DIBSECTION *)out;
      memset(result, 0, sizeof(*result));
      result->dsBm.bmWidth = bitmap->width;
      result->dsBm.bmHeight = bitmap->height;
      result->dsBm.bmWidthBytes = bitmap->pitch;
      result->dsBm.bmPlanes = 1;
      result->dsBm.bmBitsPixel = (WORD)bitmap->bits_per_pixel;
      result->dsBm.bmBits = bitmap->pixels;
      result->dsBmih.biSize = sizeof(result->dsBmih);
      result->dsBmih.biWidth = bitmap->width;
      result->dsBmih.biHeight = bitmap->height;
      result->dsBmih.biBitCount = (WORD)bitmap->bits_per_pixel;
      return sizeof(*result);
    } else {
      BITMAP *result = (BITMAP *)out;
      memset(result, 0, sizeof(*result));
      result->bmWidth = bitmap->width;
      result->bmHeight = bitmap->height;
      result->bmWidthBytes = bitmap->pitch;
      result->bmPlanes = 1;
      result->bmBitsPixel = (WORD)bitmap->bits_per_pixel;
      result->bmBits = bitmap->pixels;
      return sizeof(*result);
    }
  }
  if (header->kind == OBJECT_FONT && size > 0) {
    HFONT font = (HFONT)object;
    size_t copy_size = (size_t)size;
    if (copy_size > sizeof(font->description))
      copy_size = sizeof(font->description);
    memset(out, 0, (size_t)size);
    memcpy(out, &font->description, copy_size);
    return (int)copy_size;
  }
  return 0;
}

static void apply_rop(unsigned char *dst, unsigned char src, DWORD rop)
{
  if (rop == SRCAND)
    *dst &= src;
  else if (rop == SRCPAINT)
    *dst |= src;
  else
    *dst = src;
}

static int can_copy_indexed_pixels_directly(HDC dst, HDC src)
{
  const PALETTEENTRY *dst_colors;
  const PALETTEENTRY *src_colors;
  if (!dst || !src)
    return 0;
  if (effective_palette(dst) == effective_palette(src))
    return 1;
  dst_colors = effective_bitmap_colors(dst);
  src_colors = effective_bitmap_colors(src);
  return dst_colors == src_colors ||
         (dst_colors && src_colors &&
          memcmp(dst_colors, src_colors, 256 * sizeof(*dst_colors)) == 0);
}

/*
 * BitBlt from an 8-bit page onto a 32-bit window bitmap (how every frame of
 * the world map reaches the screen).  Same result as the per-pixel
 * read_pixel_color/write_pixel_color path, but the 256 source colors are
 * looked up once per call instead of once per pixel.  The rectangle must
 * already be clipped to both bitmaps.
 */
static BOOL blt_indexed_to_bgra32(HDC dst, int dx, int dy, int width, int height,
                                  HDC src, int sx, int sy, DWORD rop)
{
  const PALETTEENTRY *entries = effective_bitmap_colors(src);
  uint32_t bgra[256];
  int x0 = dx, x1 = dx + width, y0 = dy, y1 = dy + height;
  int x, y, i;

  for (i = 0; i < 256; ++i) {
    unsigned int r = entries ? entries[i].peRed : (unsigned int)i;
    unsigned int g = entries ? entries[i].peGreen : (unsigned int)i;
    unsigned int b = entries ? entries[i].peBlue : (unsigned int)i;
    bgra[i] = 0xff000000u | (r << 16) | (g << 8) | b;
  }
  if (dst->has_clip) {
    if (x0 < dst->clip.left) x0 = dst->clip.left;
    if (x1 > dst->clip.right) x1 = dst->clip.right;
    if (y0 < dst->clip.top) y0 = dst->clip.top;
    if (y1 > dst->clip.bottom) y1 = dst->clip.bottom;
  }
  if (x0 >= x1 || y0 >= y1)
    return TRUE;

  for (y = y0; y < y1; ++y) {
    unsigned char *target = pixel_at(dst->bitmap, x0, y);
    const unsigned char *source = pixel_at(src->bitmap, sx + (x0 - dx), sy + (y - dy));
    int count = x1 - x0;
    if (!target || !source)
      continue;
    if (rop == SRCAND || rop == SRCPAINT) {
      for (x = 0; x < count; ++x) {
        uint32_t old, color = bgra[source[x]];
        memcpy(&old, target + x * 4, 4);
        color = rop == SRCAND ? (old & color) : (old | color);
        color |= 0xff000000u;
        memcpy(target + x * 4, &color, 4);
      }
    } else {
      for (x = 0; x < count; ++x)
        memcpy(target + x * 4, &bgra[source[x]], 4);
    }
  }
  return TRUE;
}

static BOOL stretch_blt_bgr24_to_indexed(HDC dst, int dx, int dy,
                                         int dw, int dh, HDC src,
                                         int sx, int sy, int sw, int sh,
                                         int flip_x, int flip_y)
{
  const PALETTEENTRY *entries = effective_bitmap_colors(dst);
  unsigned int entries_revision = effective_bitmap_colors_revision(dst);
  int x;
  int y;
  for (y = 0; y < dh; ++y) {
    int target_y = dy + y;
    int source_y = sy + (flip_y ? dh - 1 - y : y) * sh / dh;
    int source_row;
    int target_row;
    unsigned char *source_pixels;
    unsigned char *target_pixels;
    if (target_y < 0 || target_y >= dst->bitmap->height ||
        source_y < 0 || source_y >= src->bitmap->height)
      continue;
    if (dst->has_clip &&
        (target_y < dst->clip.top || target_y >= dst->clip.bottom))
      continue;
    source_row = src->bitmap->top_down
                   ? source_y
                   : src->bitmap->height - 1 - source_y;
    target_row = dst->bitmap->top_down
                   ? target_y
                   : dst->bitmap->height - 1 - target_y;
    source_pixels = src->bitmap->pixels + source_row * src->bitmap->pitch;
    target_pixels = dst->bitmap->pixels + target_row * dst->bitmap->pitch;
    for (x = 0; x < dw; ++x) {
      int target_x = dx + x;
      int source_x = sx + (flip_x ? dw - 1 - x : x) * sw / dw;
      const unsigned char *source;
      COLORREF color;
      if (target_x < 0 || target_x >= dst->bitmap->width ||
          source_x < 0 || source_x >= src->bitmap->width)
        continue;
      if (dst->has_clip &&
          (target_x < dst->clip.left || target_x >= dst->clip.right))
        continue;
      source = source_pixels + source_x * 3;
      color = RGB(source[2], source[1], source[0]);
      target_pixels[target_x] =
          color_to_index_with_colors(color, entries, entries_revision);
    }
  }
  return TRUE;
}

BOOL BitBlt(HDC dst, int dx, int dy, int width, int height, HDC src, int sx, int sy, DWORD rop)
{
  int x, y;
  COLORREF *temp;
  if (!dst || !src || !dst->bitmap || !src->bitmap || width <= 0 || height <= 0)
    return FALSE;
  if (dx < 0) { sx -= dx; width += dx; dx = 0; }
  if (dy < 0) { sy -= dy; height += dy; dy = 0; }
  if (sx < 0) { dx -= sx; width += sx; sx = 0; }
  if (sy < 0) { dy -= sy; height += sy; sy = 0; }
  if (width > dst->bitmap->width - dx) width = dst->bitmap->width - dx;
  if (width > src->bitmap->width - sx) width = src->bitmap->width - sx;
  if (height > dst->bitmap->height - dy) height = dst->bitmap->height - dy;
  if (height > src->bitmap->height - sy) height = src->bitmap->height - sy;
  if (width <= 0 || height <= 0)
    return TRUE;
  if (dst->bitmap->bits_per_pixel == 8 && src->bitmap->bits_per_pixel == 8 &&
      can_copy_indexed_pixels_directly(dst, src) &&
      (rop == SRCCOPY || rop == SRCAND || rop == SRCPAINT)) {
    for (y = 0; y < height; ++y) {
      unsigned char *target = pixel_at(dst->bitmap, dx, dy + y);
      unsigned char *source = pixel_at(src->bitmap, sx, sy + y);
      if (!target || !source)
        continue;
      if (rop == SRCCOPY) {
        memmove(target, source, (size_t)width);
      } else {
        for (x = 0; x < width; ++x)
          apply_rop(&target[x], source[x], rop);
      }
    }
    return TRUE;
  }
  if (dst->bitmap->bits_per_pixel == 32 && src->bitmap->bits_per_pixel == 8)
    return blt_indexed_to_bgra32(dst, dx, dy, width, height, src, sx, sy, rop);
  temp = (COLORREF *)malloc((size_t)width * (size_t)height * sizeof(*temp));
  if (!temp)
    return FALSE;
  for (y = 0; y < height; ++y)
    for (x = 0; x < width; ++x) {
      temp[y * width + x] = read_pixel_color(src, sx + x, sy + y);
    }
  for (y = 0; y < height; ++y)
    for (x = 0; x < width; ++x) {
      write_pixel_color(dst, dx + x, dy + y, temp[y * width + x], rop);
    }
  free(temp);
  return TRUE;
}

BOOL StretchBlt(HDC dst, int dx, int dy, int dw, int dh, HDC src, int sx, int sy, int sw, int sh, DWORD rop)
{
  int x, y;
  int right;
  int bottom;
  int flip_x = 0;
  int flip_y = 0;
  int logical_dx = dx;
  int logical_dy = dy;
  right = map_x(dst, logical_dx + dw);
  bottom = map_y(dst, logical_dy + dh);
  dx = map_x(dst, logical_dx);
  dy = map_y(dst, logical_dy);
  dw = right - dx;
  dh = bottom - dy;
  if (dw < 0) {
    dx += dw;
    dw = -dw;
    flip_x = 1;
  }
  if (dh < 0) {
    dy += dh;
    dh = -dh;
    flip_y = 1;
  }
  if (!dst || !src || !dst->bitmap || !src->bitmap || dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0)
    return FALSE;
  if (rop == SRCCOPY && dst->bitmap->bits_per_pixel == 8 &&
      src->bitmap->bits_per_pixel == 24)
    return stretch_blt_bgr24_to_indexed(dst, dx, dy, dw, dh, src,
                                        sx, sy, sw, sh, flip_x, flip_y);
  if (dst->bitmap->bits_per_pixel == 8 && src->bitmap->bits_per_pixel == 8 &&
      can_copy_indexed_pixels_directly(dst, src) &&
      (rop == SRCCOPY || rop == SRCAND || rop == SRCPAINT)) {
    for (y = 0; y < dh; ++y) {
      int source_y = sy + (flip_y ? dh - 1 - y : y) * sh / dh;
      for (x = 0; x < dw; ++x) {
        int target_x = dx + x;
        int target_y = dy + y;
        unsigned char *source;
        unsigned char *target;
        if (dst->has_clip &&
            (target_x < dst->clip.left || target_x >= dst->clip.right ||
             target_y < dst->clip.top || target_y >= dst->clip.bottom))
          continue;
        source = pixel_at(src->bitmap,
                          sx + (flip_x ? dw - 1 - x : x) * sw / dw,
                          source_y);
        target = pixel_at(dst->bitmap, target_x, target_y);
        if (source && target)
          apply_rop(target, *source, rop);
      }
    }
    return TRUE;
  }
  for (y = 0; y < dh; ++y)
    for (x = 0; x < dw; ++x) {
      COLORREF color = read_pixel_color(
          src, sx + (flip_x ? dw - 1 - x : x) * sw / dw,
          sy + (flip_y ? dh - 1 - y : y) * sh / dh);
      if (color != UINT32_MAX)
        write_pixel_color(dst, dx + x, dy + y, color, rop);
    }
  return TRUE;
}

COLORREF GetPixel(HDC dc, int x, int y)
{
  return read_pixel_color(dc, x, y);
}

COLORREF SetPixel(HDC dc, int x, int y, COLORREF color)
{
  return SetPixelV(dc, x, y, color) ? color : (COLORREF)-1;
}

BOOL SetPixelV(HDC dc, int x, int y, COLORREF color)
{
  unsigned char *pixel = dc ? pixel_at(dc->bitmap, x, y) : NULL;
  if (!pixel)
    return FALSE;
  if (is_true_color_bitmap(dc->bitmap)) {
    color = resolve_color(dc, color);
    pixel[0] = (unsigned char)((color >> 16) & 0xff);
    pixel[1] = (unsigned char)((color >> 8) & 0xff);
    pixel[2] = (unsigned char)(color & 0xff);
    if (dc->bitmap->bits_per_pixel == 32)
      pixel[3] = 0xff;
  } else {
    *pixel = color_to_index(dc, color);
  }
  return TRUE;
}

static PaintObject *create_paint(int kind, COLORREF color, int is_null)
{
  PaintObject *object = (PaintObject *)calloc(1, sizeof(*object));
  if (object) {
    object->header.kind = kind;
    object->color = color;
    object->is_null = is_null;
    object->width = 1;
  }
  return object;
}

HBRUSH CreateSolidBrush(COLORREF color) { return create_paint(OBJECT_BRUSH, color, 0); }
HBRUSH CreateBrushIndirect(const LOGBRUSH *brush) { return CreateSolidBrush(brush ? brush->lbColor : 0); }
HBRUSH CreateHatchBrush(int hatch, COLORREF color)
{
  PaintObject *brush = create_paint(OBJECT_BRUSH, color, 0);
  if (brush) {
    brush->style = 2; /* BS_HATCHED */
    brush->hatch = hatch;
  }
  return brush;
}

static int hatch_has_foreground(int hatch, int x, int y)
{
  switch (hatch) {
  case 0: return (y & 7) == 0;                         /* HS_HORIZONTAL */
  case 1: return (x & 7) == 0;                         /* HS_VERTICAL */
  case 2: return ((x - y) & 7) == 0;                   /* HS_FDIAGONAL */
  case 3: return ((x + y) & 7) == 0;                   /* HS_BDIAGONAL */
  case 4: return (x & 7) == 0 || (y & 7) == 0;         /* HS_CROSS */
  case 5: return ((x + y) & 7) == 0 ||
                 ((x - y) & 7) == 0;                   /* HS_DIAGCROSS */
  default: return 1;
  }
}
HPEN CreatePen(int style, int width, COLORREF color)
{
  PaintObject *pen = create_paint(OBJECT_PEN, color, 0);
  if (pen) {
    pen->style = style;
    pen->width = width > 0 ? width : 1;
  }
  return pen;
}
HPEN CreatePenIndirect(const LOGPEN *pen)
{
  return CreatePen(pen ? (int)pen->lopnStyle : 0,
                   pen && pen->lopnWidth.x > 0 ? pen->lopnWidth.x : 1,
                   pen ? pen->lopnColor : 0);
}

int FillRect(HDC dc, const RECT *rect, HBRUSH brush)
{
  int x, y;
  int left;
  int top;
  int right;
  int bottom;
  PaintObject *paint = (PaintObject *)brush;
  if (!dc || !dc->bitmap || !rect)
    return 0;
  if (!paint || paint->is_null)
    return 1;
  left = map_x(dc, rect->left);
  top = map_y(dc, rect->top);
  right = map_x(dc, rect->right);
  bottom = map_y(dc, rect->bottom);
  if (paint->style == 2) {
    COLORREF foreground = resolve_color(dc, paint->color);
    COLORREF background = resolve_color(dc, dc->background_color);
    for (y = top; y < bottom; ++y)
      for (x = left; x < right; ++x) {
        if (hatch_has_foreground(paint->hatch, x, y))
          write_pixel_color(dc, x, y, foreground, SRCCOPY);
        else if (dc->background_mode == OPAQUE)
          write_pixel_color(dc, x, y, background, SRCCOPY);
      }
    return 1;
  }
  if (is_true_color_bitmap(dc->bitmap)) {
    COLORREF color = resolve_color(dc, paint->color);
    for (y = top; y < bottom; ++y)
      for (x = left; x < right; ++x) {
        unsigned char *pixel = pixel_at(dc->bitmap, x, y);
        if (pixel) {
          pixel[0] = (unsigned char)((color >> 16) & 0xff);
          pixel[1] = (unsigned char)((color >> 8) & 0xff);
          pixel[2] = (unsigned char)(color & 0xff);
          if (dc->bitmap->bits_per_pixel == 32)
            pixel[3] = 0xff;
        }
      }
  } else {
    unsigned char index = color_to_index(dc, paint->color);
    for (y = top; y < bottom; ++y)
      for (x = left; x < right; ++x) {
        unsigned char *pixel = pixel_at(dc->bitmap, x, y);
        if (pixel) *pixel = index;
      }
  }
  return 1;
}

int FrameRect(HDC dc, const RECT *rect, HBRUSH brush)
{
  RECT edge;
  if (!dc || !rect || rect->right <= rect->left || rect->bottom <= rect->top)
    return 0;
  SetRect(&edge, rect->left, rect->top, rect->right, rect->top + 1);
  FillRect(dc, &edge, brush);
  SetRect(&edge, rect->left, rect->bottom - 1, rect->right, rect->bottom);
  FillRect(dc, &edge, brush);
  SetRect(&edge, rect->left, rect->top + 1, rect->left + 1, rect->bottom - 1);
  FillRect(dc, &edge, brush);
  SetRect(&edge, rect->right - 1, rect->top + 1, rect->right, rect->bottom - 1);
  FillRect(dc, &edge, brush);
  return 1;
}

BOOL MoveToEx(HDC dc, int x, int y, POINT *old)
{
  if (!dc) return FALSE;
  if (old) { old->x = dc->cursor_x; old->y = dc->cursor_y; }
  dc->cursor_x = x; dc->cursor_y = y;
  return TRUE;
}

BOOL LineTo(HDC dc, int x1, int y1)
{
  int x0, y0, dx, sx, dy, sy, err;
  PaintObject *pen = dc ? (PaintObject *)dc->pen : NULL;
  COLORREF color = pen ? pen->color : PALETTEINDEX(255);
  if (!dc) return FALSE;
  if (pen && pen->is_null) {
    dc->cursor_x = x1;
    dc->cursor_y = y1;
    return TRUE;
  }
  x0 = dc->cursor_x; y0 = dc->cursor_y;
  dx = abs(x1 - x0); sx = x0 < x1 ? 1 : -1;
  dy = -abs(y1 - y0); sy = y0 < y1 ? 1 : -1;
  err = dx + dy;
  for (;;) {
    SetPixelV(dc, x0, y0, color);
    if (x0 == x1 && y0 == y1) break;
    if (2 * err >= dy) { err += dy; x0 += sx; }
    if (2 * err <= dx) { err += dx; y0 += sy; }
  }
  dc->cursor_x = x1; dc->cursor_y = y1;
  return TRUE;
}

BOOL Rectangle(HDC dc, int left, int top, int right, int bottom)
{
  RECT fill_rect;
  PaintObject *pen;
  int inset;
  int x;
  int y;
  if (!dc)
    return FALSE;
  SetRect(&fill_rect, left, top, right, bottom);
  FillRect(dc, &fill_rect, dc->brush);
  left = map_x(dc, left);
  top = map_y(dc, top);
  right = map_x(dc, right);
  bottom = map_y(dc, bottom);
  pen = (PaintObject *)dc->pen;
  if (!pen || pen->is_null)
    return TRUE;
  for (inset = 0; inset < pen->width && left + inset < right - inset &&
                   top + inset < bottom - inset; ++inset) {
    for (x = left + inset; x < right - inset; ++x) {
      write_pixel_color(dc, x, top + inset, pen->color, SRCCOPY);
      write_pixel_color(dc, x, bottom - 1 - inset, pen->color, SRCCOPY);
    }
    for (y = top + inset + 1; y < bottom - 1 - inset; ++y) {
      write_pixel_color(dc, left + inset, y, pen->color, SRCCOPY);
      write_pixel_color(dc, right - 1 - inset, y, pen->color, SRCCOPY);
    }
  }
  return TRUE;
}

void shandalar_dc_set_device_origin(HDC dc, int x, int y)
{
  if (!dc)
    return;
  dc->device_org_x = x;
  dc->device_org_y = y;
}

BOOL Ellipse(HDC dc, int left, int top, int right, int bottom)
{
  int i;
  int x;
  int y;
  double rx;
  double ry;
  double cx;
  double cy;
  PaintObject *brush;
  PaintObject *pen;
  if (!dc || right <= left || bottom <= top)
    return FALSE;
  left = map_x(dc, left);
  top = map_y(dc, top);
  right = map_x(dc, right);
  bottom = map_y(dc, bottom);
  if (right < left) {
    i = left; left = right; right = i;
  }
  if (bottom < top) {
    i = top; top = bottom; bottom = i;
  }
  rx = (right - left) / 2.0;
  ry = (bottom - top) / 2.0;
  cx = left + rx;
  cy = top + ry;
  brush = (PaintObject *)dc->brush;
  pen = (PaintObject *)dc->pen;
  if (brush && !brush->is_null) {
    for (y = top; y < bottom; ++y) {
      double dy = ((y + 0.5) - cy) / ry;
      for (x = left; x < right; ++x) {
        double dx = ((x + 0.5) - cx) / rx;
        if (dx * dx + dy * dy <= 1.0)
          SetPixelV(dc, x, y, brush->color);
      }
    }
  }
  if (!pen || !pen->is_null) {
    COLORREF color = pen ? pen->color : PALETTEINDEX(255);
    for (i = 0; i < 360; ++i)
      SetPixelV(dc, (int)(cx + cos(i * 3.141592653589793 / 180.0) * (rx - 0.5)),
                (int)(cy + sin(i * 3.141592653589793 / 180.0) * (ry - 0.5)),
                color);
  }
  return TRUE;
}

static int point_in_round_rect(double x, double y, int left, int top,
                               int right, int bottom, double rx, double ry)
{
  double cx;
  double cy;
  double dx;
  double dy;
  if (x >= left + rx && x < right - rx)
    return y >= top && y < bottom;
  if (y >= top + ry && y < bottom - ry)
    return x >= left && x < right;
  cx = x < left + rx ? left + rx : right - rx;
  cy = y < top + ry ? top + ry : bottom - ry;
  dx = (x - cx) / rx;
  dy = (y - cy) / ry;
  return dx * dx + dy * dy <= 1.0;
}

BOOL RoundRect(HDC dc, int left, int top, int right, int bottom,
               int ellipse_width, int ellipse_height)
{
  int logical_left = left;
  int logical_top = top;
  int x;
  int y;
  int mapped_ellipse_width;
  int mapped_ellipse_height;
  double rx;
  double ry;
  PaintObject *brush;
  PaintObject *pen;
  if (!dc || right <= left || bottom <= top)
    return FALSE;
  left = map_x(dc, left);
  top = map_y(dc, top);
  right = map_x(dc, right);
  bottom = map_y(dc, bottom);
  mapped_ellipse_width = abs(map_x(dc, logical_left + ellipse_width) -
                             map_x(dc, logical_left));
  mapped_ellipse_height = abs(map_y(dc, logical_top + ellipse_height) -
                              map_y(dc, logical_top));
  if (right < left) {
    x = left; left = right; right = x;
  }
  if (bottom < top) {
    y = top; top = bottom; bottom = y;
  }
  rx = max(mapped_ellipse_width / 2.0, 0.5);
  ry = max(mapped_ellipse_height / 2.0, 0.5);
  if (rx > (right - left) / 2.0)
    rx = (right - left) / 2.0;
  if (ry > (bottom - top) / 2.0)
    ry = (bottom - top) / 2.0;
  brush = (PaintObject *)dc->brush;
  pen = (PaintObject *)dc->pen;
  for (y = top; y < bottom; ++y) {
    for (x = left; x < right; ++x) {
      if (point_in_round_rect(x + 0.5, y + 0.5, left, top, right, bottom,
                              rx, ry)) {
        int edge = !point_in_round_rect(x - 0.5, y + 0.5, left, top, right,
                                        bottom, rx, ry) ||
                   !point_in_round_rect(x + 1.5, y + 0.5, left, top, right,
                                        bottom, rx, ry) ||
                   !point_in_round_rect(x + 0.5, y - 0.5, left, top, right,
                                        bottom, rx, ry) ||
                   !point_in_round_rect(x + 0.5, y + 1.5, left, top, right,
                                        bottom, rx, ry);
        if (edge && pen && !pen->is_null)
          SetPixelV(dc, x, y, pen->color);
        else if (brush && !brush->is_null)
          SetPixelV(dc, x, y, brush->color);
      }
    }
  }
  return TRUE;
}

static void copy_dc_to_state(DCState *state, const HDC dc)
{
  state->bitmap = dc->bitmap;
  state->palette = dc->palette;
  state->font = dc->font;
  state->text_color = dc->text_color;
  state->background_color = dc->background_color;
  state->background_mode = dc->background_mode;
  state->text_align = dc->text_align;
  state->cursor_x = dc->cursor_x;
  state->cursor_y = dc->cursor_y;
  state->pen = dc->pen;
  state->brush = dc->brush;
  state->map_mode = dc->map_mode;
  state->window_ext_x = dc->window_ext_x;
  state->window_ext_y = dc->window_ext_y;
  state->viewport_ext_x = dc->viewport_ext_x;
  state->viewport_ext_y = dc->viewport_ext_y;
  state->window_org_x = dc->window_org_x;
  state->window_org_y = dc->window_org_y;
  state->viewport_org_x = dc->viewport_org_x;
  state->viewport_org_y = dc->viewport_org_y;
  state->has_clip = dc->has_clip;
  state->clip = dc->clip;
}

static void copy_state_to_dc(HDC dc, const DCState *state)
{
  dc->bitmap = state->bitmap;
  dc->palette = state->palette;
  dc->font = state->font;
  dc->text_color = state->text_color;
  dc->background_color = state->background_color;
  dc->background_mode = state->background_mode;
  dc->text_align = state->text_align;
  dc->cursor_x = state->cursor_x;
  dc->cursor_y = state->cursor_y;
  dc->pen = state->pen;
  dc->brush = state->brush;
  dc->map_mode = state->map_mode;
  dc->window_ext_x = state->window_ext_x;
  dc->window_ext_y = state->window_ext_y;
  dc->viewport_ext_x = state->viewport_ext_x;
  dc->viewport_ext_y = state->viewport_ext_y;
  dc->window_org_x = state->window_org_x;
  dc->window_org_y = state->window_org_y;
  dc->viewport_org_x = state->viewport_org_x;
  dc->viewport_org_y = state->viewport_org_y;
  dc->has_clip = state->has_clip;
  dc->clip = state->clip;
}

int SaveDC(HDC dc)
{
  if (!dc || dc->saved_count >= (int)(sizeof(dc->saved) / sizeof(dc->saved[0])))
    return 0;
  copy_dc_to_state(&dc->saved[dc->saved_count], dc);
  reference_bitmap(dc->saved[dc->saved_count].bitmap);
  reference_font(dc->saved[dc->saved_count].font);
  ++dc->saved_count;
  return dc->saved_count;
}

BOOL RestoreDC(HDC dc, int saved)
{
  int index;
  int saved_index;
  HBITMAP old_bitmap;
  HBITMAP restored_bitmap;
  HFONT old_font;
  HFONT restored_font;
  if (!dc || !dc->saved_count || saved == 0)
    return FALSE;
  index = saved < 0 ? dc->saved_count + saved : saved - 1;
  if (index < 0 || index >= dc->saved_count)
    return FALSE;
  old_bitmap = dc->bitmap;
  restored_bitmap = dc->saved[index].bitmap;
  old_font = dc->font;
  restored_font = dc->saved[index].font;
  reference_bitmap(restored_bitmap);
  reference_font(restored_font);
  copy_state_to_dc(dc, &dc->saved[index]);
  release_bitmap(old_bitmap);
  release_font(old_font);
  for (saved_index = index; saved_index < dc->saved_count; ++saved_index) {
    release_bitmap(dc->saved[saved_index].bitmap);
    release_font(dc->saved[saved_index].font);
  }
  dc->saved_count = index;
  return TRUE;
}

int IntersectClipRect(HDC dc, int left, int top, int right, int bottom)
{
  RECT incoming;
  if (!dc)
    return 0;
  incoming.left = map_x(dc, left);
  incoming.top = map_y(dc, top);
  incoming.right = map_x(dc, right);
  incoming.bottom = map_y(dc, bottom);
  if (!dc->has_clip) {
    dc->clip = incoming;
    dc->has_clip = 1;
  } else {
    dc->clip.left = max(dc->clip.left, incoming.left);
    dc->clip.top = max(dc->clip.top, incoming.top);
    dc->clip.right = min(dc->clip.right, incoming.right);
    dc->clip.bottom = min(dc->clip.bottom, incoming.bottom);
  }
  return 1;
}

void *CreateRectRgn(int left, int top, int right, int bottom)
{
  CompatRegion *region = (CompatRegion *)calloc(1, sizeof(*region));
  if (!region) return NULL;
  region->header.kind = OBJECT_REGION;
  SetRect(&region->rect, left, top, right, bottom);
  return region;
}

HRGN CreateRectRgnIndirect(const RECT *rect)
{
  return rect ? CreateRectRgn(rect->left, rect->top, rect->right, rect->bottom)
              : NULL;
}

BOOL SetRectRgn(void *handle, int left, int top, int right, int bottom)
{
  CompatRegion *region = (CompatRegion *)handle;
  if (!region || region->header.kind != OBJECT_REGION) return FALSE;
  return SetRect(&region->rect, left, top, right, bottom);
}

int SelectClipRgn(HDC dc, void *handle)
{
  CompatRegion *region = (CompatRegion *)handle;
  if (!dc) return 0;
  if (!region) {
    dc->has_clip = 0;
    return 1;
  }
  if (region->header.kind != OBJECT_REGION) return 0;
  dc->clip = region->rect;
  dc->has_clip = 1;
  return 1;
}

BOOL SetRect(RECT *rect, int left, int top, int right, int bottom)
{
  if (!rect) return FALSE;
  rect->left = left;
  rect->top = top;
  rect->right = right;
  rect->bottom = bottom;
  return TRUE;
}

BOOL CopyRect(RECT *dst, const RECT *src)
{
  if (!dst || !src) return FALSE;
  *dst = *src;
  return TRUE;
}

BOOL OffsetRect(RECT *rect, int dx, int dy)
{
  if (!rect) return FALSE;
  rect->left += dx;
  rect->right += dx;
  rect->top += dy;
  rect->bottom += dy;
  return TRUE;
}

static void invert_focus_pixel(HDC dc, int x, int y)
{
  unsigned char *pixel;
  int component;
  if (dc->has_clip &&
      (x < dc->clip.left || x >= dc->clip.right ||
       y < dc->clip.top || y >= dc->clip.bottom))
    return;
  pixel = pixel_at(dc->bitmap, x, y);
  if (!pixel)
    return;
  for (component = 0; component < dc->bitmap->bits_per_pixel / 8; ++component)
    pixel[component] ^= 0xff;
}

BOOL DrawFocusRect(HDC dc, const RECT *rect)
{
  int left;
  int top;
  int right;
  int bottom;
  int x;
  int y;
  if (!dc || !dc->bitmap || !rect)
    return FALSE;
  left = map_x(dc, rect->left);
  top = map_y(dc, rect->top);
  right = map_x(dc, rect->right);
  bottom = map_y(dc, rect->bottom);
  if (right < left) {
    x = left;
    left = right;
    right = x;
  }
  if (bottom < top) {
    y = top;
    top = bottom;
    bottom = y;
  }
  if (right <= left || bottom <= top)
    return FALSE;

  for (x = left; x < right; x += 2) {
    invert_focus_pixel(dc, x, top);
    if (bottom - 1 != top)
      invert_focus_pixel(dc, x, bottom - 1);
  }
  for (y = top + 1; y < bottom - 1; ++y) {
    if (((y - top) & 1) != 0)
      invert_focus_pixel(dc, left, y);
    if (right - 1 != left && ((right - left + y - top - 1) & 1) == 0)
      invert_focus_pixel(dc, right - 1, y);
  }
  return TRUE;
}

int SetMapMode(HDC dc, int mode) { int old = dc ? dc->map_mode : 0; if (dc) dc->map_mode = mode; return old; }
BOOL SetWindowExtEx(HDC dc, int x, int y, LPSIZE old) { if (!dc || !x || !y) return FALSE; if (old) { old->cx = dc->window_ext_x; old->cy = dc->window_ext_y; } dc->window_ext_x = x; dc->window_ext_y = y; return TRUE; }
BOOL SetViewportExtEx(HDC dc, int x, int y, LPSIZE old) { if (!dc) return FALSE; if (old) { old->cx = dc->viewport_ext_x; old->cy = dc->viewport_ext_y; } dc->viewport_ext_x = x; dc->viewport_ext_y = y; return TRUE; }
BOOL SetWindowOrgEx(HDC dc, int x, int y, LPPOINT old) { if (!dc) return FALSE; if (old) { old->x = dc->window_org_x; old->y = dc->window_org_y; } dc->window_org_x = x; dc->window_org_y = y; return TRUE; }
BOOL SetViewportOrgEx(HDC dc, int x, int y, LPPOINT old) { if (!dc) return FALSE; if (old) { old->x = dc->viewport_org_x; old->y = dc->viewport_org_y; } dc->viewport_org_x = x; dc->viewport_org_y = y; return TRUE; }
BOOL OffsetViewportOrgEx(HDC dc, int x, int y, LPPOINT old) { if (!dc) return FALSE; if (old) { old->x = dc->viewport_org_x; old->y = dc->viewport_org_y; } dc->viewport_org_x += x; dc->viewport_org_y += y; return TRUE; }
BOOL LPtoDP(HDC dc, LPPOINT points, int count) { int i; if (!dc || !points) return FALSE; for (i = 0; i < count; ++i) { points[i].x = map_x(dc, points[i].x); points[i].y = map_y(dc, points[i].y); } return TRUE; }
BOOL DPtoLP(HDC dc, LPPOINT points, int count)
{
  int i;
  if (!dc || !points)
    return FALSE;
  if (dc->map_mode == MM_TEXT) {
    for (i = 0; i < count; ++i) {
      points[i].x = dc->window_org_x + points[i].x - dc->device_org_x -
                    dc->viewport_org_x;
      points[i].y = dc->window_org_y + points[i].y - dc->device_org_y -
                    dc->viewport_org_y;
    }
    return TRUE;
  }
  if (!dc->viewport_ext_x || !dc->viewport_ext_y)
    return FALSE;
  for (i = 0; i < count; ++i) {
    points[i].x = dc->window_org_x +
                  (points[i].x - dc->device_org_x - dc->viewport_org_x) *
                    dc->window_ext_x /
                    dc->viewport_ext_x;
    points[i].y = dc->window_org_y +
                  (points[i].y - dc->device_org_y - dc->viewport_org_y) *
                    dc->window_ext_y /
                    dc->viewport_ext_y;
  }
  return TRUE;
}
UINT SetTextAlign(HDC dc, UINT align)
{
  UINT old;
  if (!dc)
    return GDI_ERROR;
  old = dc->text_align;
  dc->text_align = align;
  return old;
}

HGDIOBJ GetStockObject(int object)
{
  if (object == DEFAULT_GUI_FONT || object == SYSTEM_FONT) {
    if (!g_default_gui_font) {
      LOGFONTA description;
      memset(&description, 0, sizeof(description));
      description.lfHeight = 16;
      description.lfWeight = FW_NORMAL;
      SDL_strlcpy(description.lfFaceName, "Benguiat Bk BT",
                  sizeof(description.lfFaceName));
      g_default_gui_font = open_font(&description);
    }
    return g_default_gui_font;
  }
  switch (object) {
  case WHITE_BRUSH: return &g_stock_white_brush;
  case LTGRAY_BRUSH: return &g_stock_light_gray_brush;
  case GRAY_BRUSH: return &g_stock_gray_brush;
  case DKGRAY_BRUSH: return &g_stock_dark_gray_brush;
  case BLACK_BRUSH: return &g_stock_black_brush;
  case NULL_BRUSH: return &g_stock_null_brush;
  case WHITE_PEN: return &g_stock_white_pen;
  case BLACK_PEN: return &g_stock_black_pen;
  case NULL_PEN: return &g_stock_null_pen;
  default: return NULL;
  }
}

HPALETTE CreatePalette(const LOGPALETTE *palette)
{
  HPALETTE result = (HPALETTE)calloc(1, sizeof(*result));
  unsigned int count;
  if (!result) return NULL;
  result->header.kind = OBJECT_PALETTE;
  result->revision = 1;
  count = palette ? palette->palNumEntries : 0;
  if (count > 256) count = 256;
  if (palette) memcpy(result->entries, palette->palPalEntry, count * sizeof(PALETTEENTRY));
  return result;
}

HPALETTE SelectPalette(HDC dc, HPALETTE palette, BOOL background)
{
  HPALETTE previous;
  (void)background;
  if (!dc) return NULL;
  previous = dc->palette; dc->palette = palette;
  return previous;
}
UINT RealizePalette(HDC dc)
{
  if (!dc || !dc->palette)
    return 0;
  g_realized_palette = dc->palette;
  return 256;
}
BOOL UnrealizeObject(HGDIOBJ object) { return object != NULL; }

UINT GetPaletteEntries(HPALETTE palette, UINT start, UINT count, PALETTEENTRY *entries)
{
  if (!palette || start >= 256) return 0;
  if (count > 256 - start) count = 256 - start;
  if (entries) memcpy(entries, palette->entries + start, count * sizeof(*entries));
  return count;
}

UINT SetPaletteEntries(HPALETTE palette, UINT start, UINT count, const PALETTEENTRY *entries)
{
  if (!palette || !entries || start >= 256) return 0;
  if (count > 256 - start) count = 256 - start;
  memcpy(palette->entries + start, entries, count * sizeof(*entries));
  ++palette->revision;
  return count;
}

UINT SetDIBColorTable(HDC dc, UINT start, UINT count, const RGBQUAD *colors)
{
  UINT i;
  if (!dc || dc->is_screen_dc || !dc->bitmap ||
      dc->bitmap->bits_per_pixel != 8 || !colors)
    return 0;
  if (count > 256 - start) count = 256 - start;
  for (i = 0; i < count; ++i) {
    dc->bitmap->color_table[start + i].peRed = colors[i].rgbRed;
    dc->bitmap->color_table[start + i].peGreen = colors[i].rgbGreen;
    dc->bitmap->color_table[start + i].peBlue = colors[i].rgbBlue;
    dc->bitmap->color_table[start + i].peFlags = 0;
  }
  dc->bitmap->has_color_table = 1;
  ++dc->bitmap->color_table_revision;
  return count;
}
int SetStretchBltMode(HDC dc, int mode) { (void)dc; return mode; }

COLORREF SetTextColor(HDC dc, COLORREF color) { COLORREF old = dc ? dc->text_color : 0; if (dc) dc->text_color = color; return old; }
COLORREF GetTextColor(HDC dc) { return dc ? dc->text_color : 0; }
COLORREF SetBkColor(HDC dc, COLORREF color) { COLORREF old = dc ? dc->background_color : 0; if (dc) dc->background_color = color; return old; }
int SetBkMode(HDC dc, int mode) { int old = dc ? dc->background_mode : 0; if (dc) dc->background_mode = mode; return old; }
int SetROP2(HDC dc, int mode) { (void)dc; return mode; }

BOOL GetTextExtentPoint32A(HDC dc, LPCSTR text, int length, SIZE *size)
{
  int width;
  int height;
  char *utf8;
  int utf8_length;
  if (!size) return FALSE;
  if (length < 0) length = (int)strlen(text);
  if (dc && dc->font && dc->font->font) {
    utf8 = utf8_from_windows_text(text, length, &utf8_length);
    if (!utf8)
      return FALSE;
    prepare_font_for_dc(dc);
    if (!TTF_GetStringSize(dc->font->font, utf8, (size_t)utf8_length, &width, &height)) {
      free(utf8);
      return FALSE;
    }
    free(utf8);
    size->cx = logical_from_device(width, device_scale_x(dc));
    size->cy = logical_from_device(height, device_scale_y(dc));
    return TRUE;
  }
  size->cx = length * 8; size->cy = 12;
  return TRUE;
}

BOOL GetTextMetricsA(HDC dc, TEXTMETRICA *metrics)
{
  double scale;
  if (!metrics) return FALSE;
  memset(metrics, 0, sizeof(*metrics));
  if (dc && dc->font && dc->font->font) {
    prepare_font_for_dc(dc);
    scale = device_scale_y(dc);
    metrics->tmHeight = logical_from_device(TTF_GetFontHeight(dc->font->font), scale);
    metrics->tmAscent = logical_from_device(TTF_GetFontAscent(dc->font->font), scale);
    metrics->tmDescent = logical_from_device(-TTF_GetFontDescent(dc->font->font), scale);
    if (dc->font->cell_height_units > dc->font->units_per_em) {
      int device_height = TTF_GetFontHeight(dc->font->font);
      int device_internal_leading = (int)lround(
          (double)device_height *
          (double)(dc->font->cell_height_units - dc->font->units_per_em) /
          (double)dc->font->cell_height_units);
      metrics->tmInternalLeading = logical_from_device(device_internal_leading, scale);
    } else {
      metrics->tmInternalLeading =
          metrics->tmHeight - metrics->tmAscent - metrics->tmDescent;
    }
  } else {
    metrics->tmHeight = 12; metrics->tmAscent = 10; metrics->tmDescent = 2;
  }
  return TRUE;
}

BOOL GetCharABCWidthsA(HDC dc, UINT first, UINT last, ABC *widths)
{
  UINT ch;
  if (!widths) return FALSE;
  if (!dc || !dc->font || !dc->font->font) {
    for (ch = first; ch <= last; ++ch) {
      widths[ch - first].abcA = 0; widths[ch - first].abcB = 8; widths[ch - first].abcC = 0;
    }
    return TRUE;
  }
  prepare_font_for_dc(dc);
  for (ch = first; ch <= last; ++ch) {
    int advance;
    if (TTF_GetGlyphMetrics(dc->font->font, cp1252_codepoint((unsigned char)ch), NULL, NULL, NULL, NULL, &advance)) {
      widths[ch - first].abcA = 0;
      widths[ch - first].abcB = (UINT)logical_from_device(advance, device_scale_x(dc));
      widths[ch - first].abcC = 0;
    } else {
      widths[ch - first].abcA = 0; widths[ch - first].abcB = 8; widths[ch - first].abcC = 0;
    }
  }
  return TRUE;
}

static void blend_text_pixel(HDC dc, int x, int y, unsigned char alpha)
{
  COLORREF foreground;
  COLORREF background;
  int fr, fg, fb;
  int br, bg, bb;
  if (!alpha)
    return;
  foreground = resolve_color(dc, dc->text_color);
  background = read_pixel_color(dc, x, y);
  if (background == UINT32_MAX)
    return;
  fr = foreground & 0xff;
  fg = (foreground >> 8) & 0xff;
  fb = (foreground >> 16) & 0xff;
  br = background & 0xff;
  bg = (background >> 8) & 0xff;
  bb = (background >> 16) & 0xff;
  write_pixel_color(dc, x, y,
                    RGB((fr * alpha + br * (255 - alpha)) / 255,
                        (fg * alpha + bg * (255 - alpha)) / 255,
                        (fb * alpha + bb * (255 - alpha)) / 255),
                    SRCCOPY);
}

static void draw_text_surface(HDC dc, SDL_Surface *surface, int draw_x, int draw_y,
                              int clip_right, int clip_bottom)
{
  int x;
  int y;
  if (!surface)
    return;
  for (y = 0; y < surface->h && draw_y + y < clip_bottom; ++y) {
    for (x = 0; x < surface->w && draw_x + x < clip_right; ++x) {
      Uint8 r;
      Uint8 g;
      Uint8 b;
      Uint8 a;
      if (SDL_ReadSurfacePixel(surface, x, y, &r, &g, &b, &a))
        blend_text_pixel(dc, draw_x + x, draw_y + y, a);
    }
  }
}

BOOL TextOutA(HDC dc, int x, int y, LPCSTR text, int length)
{
  SDL_Surface *surface;
  SDL_Color white = {255,255,255,255};
  char *utf8;
  int utf8_length;
  if (!dc || !dc->bitmap || !dc->font || !dc->font->font || !text) return FALSE;
  x = map_x(dc, x);
  y = map_y(dc, y);
  if (length < 0) length = (int)strlen(text);
  utf8 = utf8_from_windows_text(text, length, &utf8_length);
  if (!utf8)
    return FALSE;
  prepare_font_for_dc(dc);
  surface = TTF_RenderText_Blended(dc->font->font, utf8, (size_t)utf8_length, white);
  if (!surface) {
    SDL_Log("gdi: TTF_RenderText_Blended failed for \"%.*s\": %s",
            length, text, SDL_GetError());
    free(utf8);
    return FALSE;
  }
  free(utf8);
  if ((dc->text_align & TA_CENTER) == TA_CENTER)
    x -= surface->w / 2;
  else if ((dc->text_align & TA_RIGHT) == TA_RIGHT)
    x -= surface->w;
  if ((dc->text_align & TA_BASELINE) == TA_BASELINE)
    y -= TTF_GetFontAscent(dc->font->font);
  else if ((dc->text_align & TA_BOTTOM) == TA_BOTTOM)
    y -= surface->h;
  draw_text_surface(dc, surface, x, y, dc->bitmap->width, dc->bitmap->height);
  SDL_DestroySurface(surface);
  return TRUE;
}

static char *draw_text_without_prefixes(const char *text, int length,
                                        int *out_length,
                                        int *out_underline_offset)
{
  char *result = (char *)malloc((size_t)length + 1);
  int source = 0;
  int destination = 0;
  int underline_offset = -1;
  if (!result)
    return NULL;
  while (source < length) {
    if (text[source] == '&') {
      if (source + 1 >= length) {
        ++source;
        continue;
      }
      if (text[source + 1] == '&') {
        result[destination++] = '&';
        source += 2;
        continue;
      }
      ++source;
      if (underline_offset < 0)
        underline_offset = destination;
    }
    result[destination++] = text[source++];
  }
  result[destination] = '\0';
  *out_length = destination;
  *out_underline_offset = underline_offset;
  return result;
}

int DrawTextA(HDC dc, LPCSTR text, int length, RECT *rect, UINT format)
{
  SDL_Surface *surface;
  SDL_Color white = {255,255,255,255};
  int max_width;
  int draw_x;
  int draw_y;
  int rect_right;
  int rect_bottom;
  int single_line;
  int underline_offset = -1;
  int underline_x = 0;
  int underline_width = 0;
  double scale_x;
  double scale_y;
  char *utf8;
  int utf8_length;
  char *display_text = NULL;
  const char *render_text = text;
  if (!dc || !dc->bitmap || !dc->font || !dc->font->font || !text || !rect)
    return 0;
  if (length < 0)
    length = (int)strlen(text);
  if (!(format & DT_NOPREFIX)) {
    display_text = draw_text_without_prefixes(text, length, &length,
                                               &underline_offset);
    if (!display_text)
      return 0;
    render_text = display_text;
  }
  draw_x = map_x(dc, rect->left);
  draw_y = map_y(dc, rect->top);
  rect_right = map_x(dc, rect->right);
  rect_bottom = map_y(dc, rect->bottom);
  max_width = rect_right - draw_x;
  single_line = (format & DT_SINGLELINE) != 0;
  if (max_width <= 0 || (!(format & DT_CALCRECT) && rect_bottom <= draw_y)) {
    free(display_text);
    return 0;
  }
  utf8 = utf8_from_windows_text(render_text, length, &utf8_length);
  if (!utf8) {
    free(display_text);
    return 0;
  }
  prepare_font_for_dc(dc);
  surface = single_line
              ? TTF_RenderText_Blended(dc->font->font, utf8, (size_t)utf8_length, white)
              : TTF_RenderText_Blended_Wrapped(dc->font->font, utf8, (size_t)utf8_length,
                                               white, max_width);
  if (!surface) {
    free(utf8);
    free(display_text);
    return 0;
  }
  if (single_line && underline_offset >= 0) {
    char *prefix_utf8;
    char *character_utf8;
    int prefix_length;
    int character_length;
    int unused_height;
    prefix_utf8 = utf8_from_windows_text(render_text, underline_offset,
                                          &prefix_length);
    character_utf8 = utf8_from_windows_text(render_text + underline_offset, 1,
                                             &character_length);
    if (prefix_utf8) {
      TTF_GetStringSize(dc->font->font, prefix_utf8, (size_t)prefix_length,
                        &underline_x, &unused_height);
      free(prefix_utf8);
    }
    if (character_utf8) {
      TTF_GetStringSize(dc->font->font, character_utf8,
                        (size_t)character_length, &underline_width,
                        &unused_height);
      free(character_utf8);
    }
  }
  free(utf8);
  free(display_text);
  if (format & DT_CALCRECT) {
    scale_x = device_scale_x(dc);
    scale_y = device_scale_y(dc);
    rect->right = rect->left + logical_from_device(surface->w, scale_x);
    rect->bottom = rect->top + logical_from_device(surface->h, scale_y);
    SDL_DestroySurface(surface);
    return rect->bottom - rect->top;
  }
  if (format & DT_RIGHT)
    draw_x = rect_right - surface->w;
  else if (format & DT_CENTER)
    draw_x += (max_width - surface->w) / 2;
  if (single_line && (format & DT_VCENTER))
    draw_y += (rect_bottom - draw_y - surface->h) / 2;
  else if (single_line && (format & DT_BOTTOM))
    draw_y = rect_bottom - surface->h;
  draw_text_surface(dc, surface, draw_x, draw_y, rect_right, rect_bottom);
  if (underline_width > 0) {
    int underline_y = draw_y + surface->h - 1;
    int x;
    if (underline_y >= rect_bottom)
      underline_y = rect_bottom - 1;
    for (x = 0; x < underline_width && draw_x + underline_x + x < rect_right;
         ++x)
      write_pixel_color(dc, draw_x + underline_x + x, underline_y,
                        dc->text_color, SRCCOPY);
  }
  max_width = surface->h;
  SDL_DestroySurface(surface);
  return logical_from_device(max_width, device_scale_y(dc));
}

int AddFontResourceA(LPCSTR path)
{
  return path && path[0];
}

BOOL RemoveFontResourceA(LPCSTR path)
{
  (void)path;
  return TRUE;
}

static const char *font_filename_for_face(const char *face, int bold, int italic)
{
  if (!face)
    return "TT0298M_.TTF";
  if (SDL_strcasecmp(face, "Benguiat BkCn Bt") == 0)
    return "TT0530M_.TTF";
  if (SDL_strcasecmp(face, "Benguiat Bk BT") == 0)
    return "TT0127M_.TTF";
  if (SDL_strcasecmp(face, "Trebuchet MS") == 0 ||
      SDL_strcasecmp(face, "MS Sans Serif") == 0)
    return "TT0298M_.TTF";
  if (SDL_strcasecmp(face, "CentSchbook BT") == 0)
    return "TT0085M_.TTF";
  if (SDL_strcasecmp(face, "MPZurich Cn BT") == 0 ||
      SDL_strcasecmp(face, "Zurich Cn BT") == 0) {
    if (bold)
      return "TT0300M_.TTF";
    if (italic)
      return "TT0299M_.TTF";
    return "TT0298M_.TTF";
  }
  return "TT0298M_.TTF";
}

static HFONT open_font(const LOGFONTA *description)
{
  HFONT result = (HFONT)calloc(1, sizeof(*result));
  char path[1024];
  int style = TTF_STYLE_NORMAL;
  int size = description ? abs(description->lfHeight) : 12;
  const char *filename = font_filename_for_face(description ? description->lfFaceName : NULL,
                                                description && description->lfWeight >= FW_BOLD,
                                                description && description->lfItalic);
  if (!result) return NULL;
  if (!TTF_Init()) {
    free(result);
    return NULL;
  }
  result->header.kind = OBJECT_FONT;
  if (description)
    result->description = *description;
  result->size = size > 0 ? size : 12;
  result->description.lfHeight = result->description.lfHeight < 0
                                   ? -result->size
                                   : result->size;
  SDL_snprintf(path, sizeof(path), "%s/%s", g_font_root, filename);
  load_font_design_metrics(result, path);
  result->font = TTF_OpenFont(path, (float)result->size);
  if (result->font) {
    if (description && description->lfWeight >= FW_BOLD &&
        SDL_strcasecmp(filename, "TT0300M_.TTF") != 0)
      style |= TTF_STYLE_BOLD;
    if (description && description->lfItalic &&
        SDL_strcasecmp(filename, "TT0299M_.TTF") != 0)
      style |= TTF_STYLE_ITALIC;
    TTF_SetFontStyle(result->font, style);
    {
      int cell_height = TTF_GetFontHeight(result->font);
      result->font_size_to_cell_height = cell_height > 0 ? (double)result->size / (double)cell_height : 1.0;
    }
  }
  if (!result->font) {
    SDL_Log("gdi: TTF_OpenFont failed: %s: %s", path, SDL_GetError());
    free(result);
    return NULL;
  }
  return result;
}

HFONT CreateFontA(int height, int width, int escapement, int orientation, int weight,
                  DWORD italic, DWORD underline, DWORD strikeout, DWORD charset,
                  DWORD out_precision, DWORD clip_precision, DWORD quality,
                  DWORD pitch_family, LPCSTR face)
{
  LOGFONTA description;
  (void)width; (void)escapement; (void)orientation; (void)charset;
  (void)out_precision; (void)clip_precision; (void)quality; (void)pitch_family;
  memset(&description, 0, sizeof(description));
  description.lfHeight = height;
  description.lfWeight = weight;
  description.lfItalic = (BYTE)italic;
  description.lfUnderline = (BYTE)underline;
  description.lfStrikeOut = (BYTE)strikeout;
  SDL_strlcpy(description.lfFaceName, face ? face : "", sizeof(description.lfFaceName));
  return open_font(&description);
}

HFONT CreateFontIndirectA(const LOGFONTA *font) { return open_font(font); }

int SetDIBitsToDevice(HDC dc, int x, int y, DWORD width, DWORD height,
                      int src_x, int src_y, UINT start_scan, UINT scan_lines,
                      const void *bits, const BITMAPINFO *info, UINT usage)
{
  int source_bpp;
  int source_width;
  int row;
  int src_pitch;
  (void)src_x; (void)src_y; (void)start_scan; (void)scan_lines;
  if (!dc || !dc->bitmap || !bits || !info) return 0;
  source_bpp = info->bmiHeader.biBitCount;
  source_width = abs(info->bmiHeader.biWidth);
  if (source_width == 0)
    source_width = (int)width;
  src_pitch = (source_width * source_bpp / 8 + 3) & ~3;
  for (row = 0; row < (int)height; ++row) {
    int col;
    for (col = 0; col < (int)width; ++col) {
      const unsigned char *source = (const unsigned char *)bits + row * src_pitch;
      if (source_bpp == 8 && dc->bitmap->bits_per_pixel == 8) {
        unsigned char *target = pixel_at(dc->bitmap, x + col, y + row);
        if (target)
          *target = source[col];
      } else {
        COLORREF color;
        if (source_bpp == 8) {
          unsigned int palette_index = source[col];
          if (usage == DIB_RGB_COLORS) {
            const RGBQUAD *entry = &info->bmiColors[palette_index];
            color = RGB(entry->rgbRed, entry->rgbGreen, entry->rgbBlue);
          } else {
            HPALETTE palette = effective_palette(dc);
            unsigned int mapped_index = ((const WORD *)info->bmiColors)[palette_index];
            if (palette) {
              const PALETTEENTRY *entry = &palette->entries[mapped_index & 0xff];
              color = RGB(entry->peRed, entry->peGreen, entry->peBlue);
            } else {
              color = RGB(mapped_index, mapped_index, mapped_index);
            }
          }
        } else {
          const unsigned char *pixel = source + col * (source_bpp / 8);
          color = RGB(pixel[2], pixel[1], pixel[0]);
        }
        write_pixel_color(dc, x + col, y + row, color, SRCCOPY);
      }
    }
  }
  return (int)height;
}

int MessageBoxA(HWND window, LPCSTR message, LPCSTR title, UINT flags)
{
  UINT button_type = flags & 0x0f;
  const char *caption = title ? title : "Facemaker";
  const char *text = message ? message : "";
  (void)window;

  SDL_MessageBoxButtonData buttons[3];
  SDL_MessageBoxData data;
  int selected = -1;
  memset(&data, 0, sizeof(data));
  data.title = caption;
  data.message = text;
  data.buttons = buttons;
  switch (flags & 0xf0) {
  case MB_ICONHAND: data.flags = SDL_MESSAGEBOX_ERROR; break;
  case MB_ICONEXCLAMATION: data.flags = SDL_MESSAGEBOX_WARNING; break;
  default: data.flags = SDL_MESSAGEBOX_INFORMATION; break;
  }
  if (button_type == MB_YESNO || button_type == MB_YESNOCANCEL) {
    buttons[0] = (SDL_MessageBoxButtonData){SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, IDYES, "Yes"};
    buttons[1] = (SDL_MessageBoxButtonData){button_type == MB_YESNO ? SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT : 0, IDNO, "No"};
    data.numbuttons = 2;
    if (button_type == MB_YESNOCANCEL) {
      buttons[2] = (SDL_MessageBoxButtonData){SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, IDCANCEL, "Cancel"};
      data.numbuttons = 3;
    }
  } else {
    buttons[0] = (SDL_MessageBoxButtonData){SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT |
                                          SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, IDOK, "OK"};
    data.numbuttons = 1;
  }
  if (!SDL_ShowMessageBox(&data, &selected) || selected == -1)
    return button_type == MB_YESNO ? IDNO :
           button_type == MB_YESNOCANCEL ? IDCANCEL : IDOK;
  return selected;
}

UINT GetModuleFileNameA(HMODULE module, LPSTR buffer, UINT size)
{
  (void)module;
  if (!buffer || !size)
    return 0;
  SDL_strlcpy(buffer, g_module_path, size);
  return (UINT)strlen(buffer);
}

void shandalar_win32_set_module_path(LPCSTR path)
{
  size_t i;
  SDL_strlcpy(g_module_path, path ? path : ".\\shandalar.exe", sizeof(g_module_path));
  for (i = 0; g_module_path[i]; ++i)
    if (g_module_path[i] == '/') g_module_path[i] = '\\';
}

int GetPrivateProfileIntA(LPCSTR section, LPCSTR key, int default_value, LPCSTR filename)
{
  char value[64];
  char *end;
  long parsed;
  if (!GetPrivateProfileStringA(section, key, "", value, sizeof(value), filename) || !value[0])
    return default_value;
  parsed = strtol(value, &end, 10);
  return end == value ? default_value : (int)parsed;
}

DWORD GetPrivateProfileStringA(LPCSTR section, LPCSTR key, LPCSTR default_value,
                               LPSTR returned_string, DWORD size, LPCSTR filename)
{
  FILE *file;
  char path[1024];
  char line[512];
  int in_section = 0;
  if (!returned_string || !size)
    return 0;
  SDL_strlcpy(path, filename ? filename : "", sizeof(path));
  for (char *cursor = path; *cursor; ++cursor)
    if (*cursor == '\\')
      *cursor = '/';
  file = fopen(path, "rb");
  if (file) {
    while (fgets(line, sizeof(line), file)) {
      char *cursor = line;
      char *equals;
      char *value;
      char *end;
      while (*cursor == ' ' || *cursor == '\t')
        ++cursor;
      if (*cursor == '[') {
        char *close = strchr(cursor + 1, ']');
        if (close) {
          *close = '\0';
          in_section = SDL_strcasecmp(cursor + 1, section ? section : "") == 0;
        }
        continue;
      }
      if (!in_section || *cursor == ';' || *cursor == '#' || !*cursor)
        continue;
      equals = strchr(cursor, '=');
      if (!equals)
        continue;
      *equals = '\0';
      end = equals - 1;
      while (end >= cursor && (*end == ' ' || *end == '\t'))
        *end-- = '\0';
      if (SDL_strcasecmp(cursor, key ? key : "") != 0)
        continue;
      value = equals + 1;
      while (*value == ' ' || *value == '\t')
        ++value;
      end = value + strlen(value);
      while (end > value && (end[-1] == '\r' || end[-1] == '\n' ||
                             end[-1] == ' ' || end[-1] == '\t'))
        *--end = '\0';
      if (end - value >= 2 && value[0] == '"' && end[-1] == '"') {
        ++value;
        end[-1] = '\0';
      }
      SDL_strlcpy(returned_string, value, size);
      fclose(file);
      return (DWORD)strlen(returned_string);
    }
    fclose(file);
  }
  SDL_strlcpy(returned_string, default_value ? default_value : "", size);
  return (DWORD)strlen(returned_string);
}

BOOL GetVersionExA(OSVERSIONINFOA *version_info)
{
  if (!version_info)
    return FALSE;
  version_info->dwMajorVersion = 10;
  version_info->dwMinorVersion = 0;
  version_info->dwBuildNumber = 0;
  version_info->dwPlatformId = 2;
  return TRUE;
}

void OutputDebugStringA(LPCSTR message)
{
  if (message)
    SDL_Log("%s", message);
}

int wsprintfA(LPSTR buffer, LPCSTR format, ...)
{
  int result;
  va_list args;
  va_start(args, format);
  result = vsprintf(buffer, format, args);
  va_end(args);
  return result;
}

int lstrlenA(LPCSTR text) { return text ? (int)strlen(text) : 0; }

BOOL CloseHandle(HANDLE handle) { (void)handle; return TRUE; }
void *GlobalAlloc(UINT flags, size_t size) { (void)flags; return malloc(size); }
void *GlobalLock(void *memory) { return memory; }
BOOL GlobalUnlock(void *memory) { (void)memory; return TRUE; }
void *GlobalHandle(void *memory) { return memory; }
void *GlobalFree(void *memory) { free(memory); return NULL; }
BOOL GdiFlush(void) { return TRUE; }
DWORD GdiGetBatchLimit(void) { return 0; }
DWORD GdiSetBatchLimit(DWORD limit) { return limit; }

HDC CreateDCA(LPCSTR driver, LPCSTR device, LPCSTR output, const void *init_data)
{
  (void)driver;
  (void)device;
  (void)output;
  (void)init_data;
  return shandalar_create_screen_dc(1024, 768);
}

BOOL GetCharWidthA(HDC dc, UINT first, UINT last, int *widths)
{
  UINT character;
  if (!widths || last < first)
    return FALSE;
  for (character = first; character <= last; ++character) {
    char text[2] = {(char)character, '\0'};
    SIZE size;
    if (!GetTextExtentPoint32A(dc, text, 1, &size))
      return FALSE;
    widths[character - first] = size.cx;
  }
  return TRUE;
}

int GetDeviceCaps(HDC dc, int index)
{
  if (index == RASTERCAPS)
    return dc && dc->bitmap && dc->bitmap->bits_per_pixel <= 8 ? RC_PALETTE : 0;
  if (index == BITSPIXEL)
    return dc && dc->bitmap ? dc->bitmap->bits_per_pixel : 32;
  if (index == PLANES)
    return 1;
  if (!dc || !dc->bitmap)
    return 0;
  if (index == HORZRES)
    return dc->bitmap->width;
  if (index == VERTRES)
    return dc->bitmap->height;
  return 0;
}

void InitializeCriticalSection(CRITICAL_SECTION *section) { if (section) section->unused = 0; }
void DeleteCriticalSection(CRITICAL_SECTION *section) { (void)section; }
void EnterCriticalSection(CRITICAL_SECTION *section) { (void)section; }
void LeaveCriticalSection(CRITICAL_SECTION *section) { (void)section; }

int ShowCursor(BOOL show)
{
  static int cursor_display_count;
  cursor_display_count += show ? 1 : -1;
  return cursor_display_count;
}

HDC shandalar_create_screen_dc(int width, int height)
{
  BITMAPINFO info;
  HDC dc = CreateCompatibleDC(NULL);
  HBITMAP bitmap;
  void *bits;
  memset(&info, 0, sizeof(info));
  info.bmiHeader.biWidth = width;
  info.bmiHeader.biHeight = -height;
  /* Keep resource DIBs indexed, but compose windows in true color like a
   * Win9x desktop running above 256-color mode. */
  info.bmiHeader.biBitCount = 32;
  bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, NULL, 0);
  SelectObject(dc, bitmap);
  dc->is_screen_dc = 1;
  return dc;
}

void shandalar_destroy_screen_dc(HDC dc)
{
  if (!dc)
    return;
  DeleteObject(dc->bitmap);
  DeleteDC(dc);
}

void shandalar_set_screen_dc(HDC dc) { (void)dc; }
const void *shandalar_dc_pixels(HDC dc, int *pitch)
{
  if (!dc || !dc->bitmap) return NULL;
  if (pitch) *pitch = dc->bitmap->pitch;
  return dc->bitmap->pixels;
}
BOOL shandalar_dc_blit_argb8888(HDC dc, const uint32_t *pixels,
                                 int pitch_bytes, int width, int height)
{
  static const PALETTEENTRY *cached_colors;
  static unsigned int cached_revision;
  static unsigned int cached_palette_hash;
  static unsigned char palette_indices[32768];
  static unsigned char palette_indices_valid[32768];
  const PALETTEENTRY *colors;
  unsigned int colors_revision;
  unsigned int palette_hash = 2166136261u;
  int x;
  int y;
  if (!dc || !dc->bitmap || !pixels || pitch_bytes < width * 4)
    return FALSE;
  if (width > dc->bitmap->width)
    width = dc->bitmap->width;
  if (height > dc->bitmap->height)
    height = dc->bitmap->height;
  colors = effective_bitmap_colors(dc);
  colors_revision = effective_bitmap_colors_revision(dc);
  if (colors) {
    const unsigned char *palette_bytes = (const unsigned char *)colors;
    size_t byte_index;
    for (byte_index = 0; byte_index < 256 * sizeof(*colors); ++byte_index)
      palette_hash = (palette_hash ^ palette_bytes[byte_index]) * 16777619u;
  } else {
    palette_hash = 0;
  }
  if (cached_colors != colors ||
      cached_revision != colors_revision ||
      cached_palette_hash != palette_hash) {
    cached_colors = colors;
    cached_revision = colors_revision;
    cached_palette_hash = palette_hash;
    memset(palette_indices_valid, 0, sizeof(palette_indices_valid));
  }
  for (y = 0; y < height; ++y) {
    const uint32_t *source =
        (const uint32_t *)((const unsigned char *)pixels + y * pitch_bytes);
    for (x = 0; x < width; ++x) {
      uint32_t pixel = source[x];
      unsigned int r = (pixel >> 16) & 0xff;
      unsigned int g = (pixel >> 8) & 0xff;
      unsigned int b = pixel & 0xff;
      if (is_true_color_bitmap(dc->bitmap)) {
        write_pixel_color(dc, x, y, RGB(r, g, b), SRCCOPY);
      } else {
        unsigned int key = ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3);
        unsigned char *destination = pixel_at(dc->bitmap, x, y);
        if (!palette_indices_valid[key]) {
          palette_indices[key] = color_to_index(
              dc, RGB((r >> 3) * 255 / 31,
                      (g >> 3) * 255 / 31,
                      (b >> 3) * 255 / 31));
          palette_indices_valid[key] = 1;
        }
        if (destination)
          *destination = palette_indices[key];
      }
    }
  }
  return TRUE;
}

void shandalar_set_default_font_root(const char *root)
{
  char *cursor;
  SDL_strlcpy(g_font_root, root ? root : "", sizeof(g_font_root));
  for (cursor = g_font_root; *cursor; ++cursor) {
    if (*cursor == '\\')
      *cursor = '/';
  }
}

const char *shandalar_default_font_root(void)
{
  return g_font_root;
}

BOOL shandalar_dc_copy_rgba(HDC dc, uint32_t *pixels, int pitch_bytes)
{
  HBITMAP bitmap;
  const PALETTEENTRY *entries;
  uint32_t rgba_palette[256];
  int x, y, height, width;
  if (!dc || !dc->bitmap || !pixels || pitch_bytes < dc->bitmap->width * 4)
    return FALSE;
  bitmap = dc->bitmap;
  height = bitmap->height;
  width = bitmap->width;
  if (is_true_color_bitmap(bitmap)) {
    unsigned char *base = bitmap->pixels;
    int src_pitch = bitmap->pitch, top_down = bitmap->top_down;
    int bytes_per_pixel = bitmap->bits_per_pixel / 8;
    for (y = 0; y < height; ++y) {
      int row = top_down ? y : height - 1 - y;
      const unsigned char *src = base + row * src_pitch;
      uint32_t *dst = (uint32_t *)((unsigned char *)pixels + y * pitch_bytes);
      if (bytes_per_pixel == 4) {
        /* BGRA in memory is 0xAARRGGBB as a little-endian word already. */
        for (x = 0; x < width; ++x) {
          uint32_t p;
          memcpy(&p, src + x * 4, 4);
          dst[x] = p | 0xff000000u;
        }
      } else {
        for (x = 0; x < width; ++x) {
          const unsigned char *p = src + x * bytes_per_pixel;
          dst[x] = 0xff000000u | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
        }
      }
    }
  } else if ((entries = effective_bitmap_colors(dc)) != NULL) {
    unsigned char *base = bitmap->pixels;
    int src_pitch = bitmap->pitch, top_down = bitmap->top_down;
    for (x = 0; x < 256; ++x) {
      const PALETTEENTRY *entry = &entries[x];
      rgba_palette[x] = 0xff000000u | ((uint32_t)entry->peRed << 16) |
                        ((uint32_t)entry->peGreen << 8) | entry->peBlue;
    }
    for (y = 0; y < height; ++y) {
      int row = top_down ? y : height - 1 - y;
      unsigned char *src = base + row * src_pitch;
      uint32_t *dst = (uint32_t *)((unsigned char *)pixels + y * pitch_bytes);
      for (x = 0; x < width; ++x)
        dst[x] = rgba_palette[src[x]];
    }
  } else {
    unsigned char *base = bitmap->pixels;
    int src_pitch = bitmap->pitch, top_down = bitmap->top_down;
    for (y = 0; y < height; ++y) {
      int row = top_down ? y : height - 1 - y;
      unsigned char *src = base + row * src_pitch;
      uint32_t *dst = (uint32_t *)((unsigned char *)pixels + y * pitch_bytes);
      for (x = 0; x < width; ++x) {
        unsigned char v = src[x];
        dst[x] = 0xff000000u | ((uint32_t)v << 16) | ((uint32_t)v << 8) | v;
      }
    }
  }
  return TRUE;
}

BOOL shandalar_dc_snapshot_changed(HDC dc, ShandalarDcSnapshot *snapshot)
{
  HBITMAP bitmap;
  const PALETTEENTRY *entries = NULL;
  int header[5];
  size_t pixel_bytes, palette_bytes, size;
  unsigned char *data;
  BOOL changed;
  if (!dc || !dc->bitmap || !dc->bitmap->pixels || !snapshot)
    return TRUE;
  bitmap = dc->bitmap;
  if (bitmap->pitch <= 0 || bitmap->height <= 0)
    return TRUE;
  header[0] = bitmap->width;
  header[1] = bitmap->height;
  header[2] = bitmap->pitch;
  header[3] = bitmap->bits_per_pixel;
  header[4] = bitmap->top_down;
  /* The colors only matter for 8-bit bitmaps. A palette change alone (for
   * example a fade) changes the picture without touching the pixels. */
  if (!is_true_color_bitmap(bitmap))
    entries = effective_bitmap_colors(dc);
  palette_bytes = entries ? 256 * sizeof(PALETTEENTRY) : 0;
  pixel_bytes = (size_t)bitmap->pitch * (size_t)bitmap->height;
  size = sizeof(header) + palette_bytes + pixel_bytes;
  if (snapshot->size != size) {
    data = (unsigned char *)SDL_realloc(snapshot->data, size);
    if (!data)
      return TRUE;
    snapshot->data = data;
    snapshot->size = size;
    changed = TRUE;
  } else {
    data = snapshot->data;
    changed = memcmp(data, header, sizeof(header)) != 0 ||
              (palette_bytes &&
               memcmp(data + sizeof(header), entries, palette_bytes) != 0) ||
              memcmp(data + sizeof(header) + palette_bytes, bitmap->pixels,
                     pixel_bytes) != 0;
  }
  if (changed) {
    memcpy(data, header, sizeof(header));
    if (palette_bytes)
      memcpy(data + sizeof(header), entries, palette_bytes);
    memcpy(data + sizeof(header) + palette_bytes, bitmap->pixels, pixel_bytes);
  }
  return changed;
}

void shandalar_dc_snapshot_free(ShandalarDcSnapshot *snapshot)
{
  if (!snapshot)
    return;
  SDL_free(snapshot->data);
  snapshot->data = NULL;
  snapshot->size = 0;
}

COLORREF shandalar_dc_resolve_color(HDC dc, COLORREF color)
{
  return resolve_color(dc, color);
}

BOOL InflateRect(RECT *rect, int dx, int dy)
{
  if (!rect) return FALSE;
  rect->left -= dx;
  rect->right += dx;
  rect->top -= dy;
  rect->bottom += dy;
  return TRUE;
}

BOOL PtInRect(const RECT *rect, POINT point)
{
  return rect && point.x >= rect->left && point.x < rect->right &&
         point.y >= rect->top && point.y < rect->bottom;
}

BOOL IsRectEmpty(const RECT *rect)
{
  return !rect || rect->right <= rect->left || rect->bottom <= rect->top;
}

BOOL UnionRect(RECT *destination, const RECT *first, const RECT *second)
{
  if (!destination || !first || !second)
    return FALSE;
  destination->left = min(first->left, second->left);
  destination->top = min(first->top, second->top);
  destination->right = max(first->right, second->right);
  destination->bottom = max(first->bottom, second->bottom);
  return destination->right > destination->left &&
         destination->bottom > destination->top;
}

double shandalar_set_font_device_scale(double scale)
{
  double old = g_font_device_scale;
  g_font_device_scale = scale > 0.0 ? scale : 1.0;
  return old;
}
