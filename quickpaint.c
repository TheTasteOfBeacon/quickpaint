/* Quick Paint - a very light Paint-like drawing app for GNOME, in C + GTK 4.
 * SPDX-License-Identifier: MIT
 *
 * The canvas is an always-opaque cairo ARGB32 surface, shown as one texture scaled by the renderer
 * (nearest) and updated only in the rectangles that changed. Undo steps store only the touched crops. */
#include <gtk/gtk.h>
#include <glib/gi18n.h>
#include <locale.h>
#include <math.h>
#include <string.h>

#define APP_ID     "io.github.TheTasteOfBeacon.QuickPaint"
#ifndef LOCALEDIR
#define LOCALEDIR  "/usr/share/locale"
#endif
#define HANDLE     7
#define MARGIN     6
#define UNDO_BYTES ((gsize)384 << 20)
#define NEW_W      1280
#define NEW_H      720

enum { T_SELECT, T_PENCIL, T_BRUSH, T_ERASER, T_FILL, T_PICKER, T_TEXT, T_LINE, T_RECT, T_ELLIPSE, T_N };
static const char *tool_tip[T_N] = {
  N_("Select (Ctrl+A for all, drag to move, handles to resize)"), N_("Pencil"), N_("Brush"), N_("Eraser (color 2)"),
  N_("Fill"), N_("Color picker"), N_("Text"), N_("Line (Shift: 45° steps)"),
  N_("Rectangle (Shift: square)"), N_("Ellipse (Shift: circle)"),
};
enum { R_W = 1, R_H = 2 };
enum { H_L = 1, H_R = 2, H_T = 4, H_B = 8 }; /* sides moved by a selection handle */
static const int SEL_HANDLES[8] = {H_L | H_T, H_T, H_R | H_T, H_R, H_R | H_B, H_B, H_L | H_B, H_L};
static gboolean sel_handles_shown(void);
static void sel_handle_pos(int h, double *x, double *y);
enum { P_NONE, P_NEW, P_OPEN, P_CLOSE };

typedef struct { int x, y; gboolean full; cairo_surface_t *before, *after; } Undo;

static struct {
  GtkApplication *app;
  GtkWidget *win, *canvas, *scroll, *status, *swatch[2], *mode_dd, *font_btn, *tool_btn[T_N];
  GtkWidget *text_pop, *text_entry;
  cairo_surface_t *img, *snap; int W, H;
  GdkTexture *tex; cairo_region_t *dirty; gboolean dirty_all;
  double zoom, mx, my; gboolean hover; const char *cursor;
  int tool, size, mode; GdkRGBA col[2];
  gboolean drawing; int btn, x0, y0, lx, ly;
  int bx0, by0, bx1, by1;               /* rectangle touched by the current operation */
  gboolean prev; int px0, py0, px1, py1; /* shape preview */
  gboolean sel, floating, moving, marquee; int sx, sy, sw, sh, ox, oy;
  cairo_surface_t *sel_img; GdkTexture *sel_tex;
  int resize, rw, rh;
  int shandle, ax, ay, aw, ah;          /* selection handle being dragged, rectangle before the drag */
  int text_x, text_y, text_btn;
  GPtrArray *undo, *redo; gsize undo_bytes;
  GFile *file, *pending_file; gboolean modified; int pending;
} S;

static const guint32 palette[20] = {
  0x000000, 0x7F7F7F, 0x880015, 0xED1C24, 0xFF7F27, 0xFFF200, 0x22B14C, 0x00A2E8, 0x3F48CC, 0xA349A4,
  0xFFFFFF, 0xC3C3C3, 0xB97A57, 0xFFAEC9, 0xFFC90E, 0xEFE4B0, 0xB5E61D, 0x99D9EA, 0x7092BE, 0xC8BFE7,
};
static GdkRGBA pal_rgba[20];

/* ---------- surfaces ---------- */

static cairo_surface_t *surf_new(int w, int h) { return cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h); }

static cairo_surface_t *surf_crop(cairo_surface_t *src, int x, int y, int w, int h) {
  cairo_surface_t *d = surf_new(w, h);
  cairo_t *cr = cairo_create(d);
  cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_surface(cr, src, -x, -y);
  cairo_paint(cr);
  cairo_destroy(cr);
  return d;
}

static cairo_surface_t *surf_copy(cairo_surface_t *s) {
  return surf_crop(s, 0, 0, cairo_image_surface_get_width(s), cairo_image_surface_get_height(s));
}

static void surf_put(cairo_surface_t *dst, cairo_surface_t *src, int x, int y, cairo_operator_t op) {
  cairo_t *cr = cairo_create(dst);
  cairo_set_operator(cr, op);
  cairo_set_source_surface(cr, src, x, y);
  cairo_rectangle(cr, x, y, cairo_image_surface_get_width(src), cairo_image_surface_get_height(src));
  cairo_fill(cr);
  cairo_destroy(cr);
}

static cairo_surface_t *surf_solid(int w, int h, const GdkRGBA *c) {
  cairo_surface_t *s = surf_new(w, h);
  cairo_t *cr = cairo_create(s);
  gdk_cairo_set_source_rgba(cr, c);
  cairo_paint(cr);
  cairo_destroy(cr);
  return s;
}

static GdkTexture *surf_texture(cairo_surface_t *s) {
  cairo_surface_flush(s);
  int st = cairo_image_surface_get_stride(s), h = cairo_image_surface_get_height(s);
  GBytes *b = g_bytes_new(cairo_image_surface_get_data(s), (gsize)st * h);
  GdkTexture *t = gdk_memory_texture_new(cairo_image_surface_get_width(s), h, GDK_MEMORY_DEFAULT, b, st);
  g_bytes_unref(b);
  return t;
}

/* Texture -> opaque surface: transparency goes onto white (or stays, with keep_alpha). */
static cairo_surface_t *texture_surf(GdkTexture *t, gboolean keep_alpha) {
  int w = gdk_texture_get_width(t), h = gdk_texture_get_height(t);
  cairo_surface_t *raw = surf_new(w, h);
  cairo_surface_flush(raw);
  gdk_texture_download(t, cairo_image_surface_get_data(raw), cairo_image_surface_get_stride(raw));
  cairo_surface_mark_dirty(raw);
  if (keep_alpha) return raw;
  GdkRGBA white = {1, 1, 1, 1};
  cairo_surface_t *s = surf_solid(w, h, &white);
  surf_put(s, raw, 0, 0, CAIRO_OPERATOR_OVER);
  cairo_surface_destroy(raw);
  return s;
}

static guint32 rgba_px(const GdkRGBA *c) {
  return 0xFF000000u | (guint32)lround(c->red * 255) << 16 | (guint32)lround(c->green * 255) << 8 |
         (guint32)lround(c->blue * 255);
}

/* ---------- state, title, status bar ---------- */

static void update_title(void) {
  char *name = S.file ? g_file_get_basename(S.file) : g_strdup(_("Untitled"));
  char *t = g_strdup_printf("%s%s - Quick Paint", S.modified ? "• " : "", name);
  gtk_window_set_title(GTK_WINDOW(S.win), t);
  g_free(t);
  g_free(name);
}

static void set_modified(gboolean m) {
  if (S.modified == m) return;
  S.modified = m;
  update_title();
}

static void update_status(void) {
  GString *s = g_string_new(NULL);
  int ix = (int)floor(S.mx / S.zoom), iy = (int)floor(S.my / S.zoom);
  if (S.hover && ix >= 0 && iy >= 0 && ix < S.W && iy < S.H) g_string_append_printf(s, "%d, %d px    ", ix, iy);
  if (S.resize) g_string_append_printf(s, "%d × %d px", S.rw, S.rh);
  else g_string_append_printf(s, "%d × %d px", S.W, S.H);
  if (S.sel || S.marquee) g_string_append_printf(s, _("    selection %d × %d"), S.sw, S.sh);
  g_string_append_printf(s, "    %g%%", S.zoom * 100);
  gtk_label_set_text(GTK_LABEL(S.status), s->str);
  g_string_free(s, TRUE);
}

/* ---------- touched area and texture ---------- */

static void touch(int x0, int y0, int x1, int y1) {
  x0 = MAX(x0, 0); y0 = MAX(y0, 0); x1 = MIN(x1, S.W); y1 = MIN(y1, S.H);
  if (x0 >= x1 || y0 >= y1) return;
  S.bx0 = MIN(S.bx0, x0); S.by0 = MIN(S.by0, y0); S.bx1 = MAX(S.bx1, x1); S.by1 = MAX(S.by1, y1);
  cairo_rectangle_int_t r = {x0, y0, x1 - x0, y1 - y0};
  cairo_region_union_rectangle(S.dirty, &r);
  gtk_widget_queue_draw(S.canvas);
}

static void tex_update(void) {
  if (S.tex && !S.dirty_all && cairo_region_is_empty(S.dirty)) return;
  cairo_surface_flush(S.img);
  int st = cairo_image_surface_get_stride(S.img);
  GBytes *b = g_bytes_new(cairo_image_surface_get_data(S.img), (gsize)st * S.H);
  GdkMemoryTextureBuilder *tb = gdk_memory_texture_builder_new();
  gdk_memory_texture_builder_set_bytes(tb, b);
  gdk_memory_texture_builder_set_stride(tb, st);
  gdk_memory_texture_builder_set_width(tb, S.W);
  gdk_memory_texture_builder_set_height(tb, S.H);
  gdk_memory_texture_builder_set_format(tb, GDK_MEMORY_DEFAULT);
  if (S.tex && !S.dirty_all) {
    gdk_memory_texture_builder_set_update_texture(tb, S.tex);
    gdk_memory_texture_builder_set_update_region(tb, S.dirty);
  }
  GdkTexture *t = gdk_memory_texture_builder_build(tb);
  g_object_unref(tb);
  g_bytes_unref(b);
  g_clear_object(&S.tex);
  S.tex = t;
  cairo_region_destroy(S.dirty);
  S.dirty = cairo_region_create();
  S.dirty_all = FALSE;
}

/* ---------- undo / redo ---------- */

static gsize undo_size(Undo *u) {
  return (gsize)cairo_image_surface_get_stride(u->before) * cairo_image_surface_get_height(u->before) +
         (gsize)cairo_image_surface_get_stride(u->after) * cairo_image_surface_get_height(u->after);
}

static void undo_free(gpointer p) {
  Undo *u = p;
  cairo_surface_destroy(u->before);
  cairo_surface_destroy(u->after);
  g_free(u);
}

static void push_undo(Undo *u) {
  g_ptr_array_add(S.undo, u);
  S.undo_bytes += undo_size(u);
  g_ptr_array_set_size(S.redo, 0);
  while (S.undo_bytes > UNDO_BYTES && S.undo->len > 1) {
    S.undo_bytes -= undo_size(S.undo->pdata[0]);
    g_ptr_array_remove_index(S.undo, 0);
  }
  set_modified(TRUE);
}

static void clear_history(void) {
  g_ptr_array_set_size(S.undo, 0);
  g_ptr_array_set_size(S.redo, 0);
  S.undo_bytes = 0;
}

static void op_begin(void) {
  if (!S.snap || cairo_image_surface_get_width(S.snap) != S.W || cairo_image_surface_get_height(S.snap) != S.H) {
    if (S.snap) cairo_surface_destroy(S.snap);
    S.snap = surf_new(S.W, S.H);
  }
  cairo_surface_flush(S.img);
  cairo_surface_flush(S.snap);
  memcpy(cairo_image_surface_get_data(S.snap), cairo_image_surface_get_data(S.img),
         (gsize)cairo_image_surface_get_stride(S.img) * S.H);
  cairo_surface_mark_dirty(S.snap);
  S.bx0 = S.by0 = G_MAXINT;
  S.bx1 = S.by1 = G_MININT;
}

static void op_end(void) {
  if (S.bx0 >= S.bx1 || S.by0 >= S.by1) return;
  Undo *u = g_new0(Undo, 1);
  u->x = S.bx0; u->y = S.by0;
  u->before = surf_crop(S.snap, S.bx0, S.by0, S.bx1 - S.bx0, S.by1 - S.by0);
  u->after = surf_crop(S.img, S.bx0, S.by0, S.bx1 - S.bx0, S.by1 - S.by0);
  S.bx0 = S.by0 = G_MAXINT;
  S.bx1 = S.by1 = G_MININT;
  push_undo(u);
}

static void set_image(cairo_surface_t *n) {
  if (S.img) cairo_surface_destroy(S.img);
  S.img = n;
  S.W = cairo_image_surface_get_width(n);
  S.H = cairo_image_surface_get_height(n);
  S.dirty_all = TRUE;
  gtk_widget_queue_resize(S.canvas);
  update_status();
}

static void drop_floating(void) {
  if (S.sel_img) cairo_surface_destroy(S.sel_img);
  g_clear_object(&S.sel_tex);
  S.sel_img = NULL;
  S.floating = FALSE;
}

/* The floating selection at its current size: the handles stretch it (nearest neighbour, like the preview). */
static cairo_surface_t *sel_scaled(void) {
  int w = cairo_image_surface_get_width(S.sel_img), h = cairo_image_surface_get_height(S.sel_img);
  if (w == S.sw && h == S.sh) return cairo_surface_reference(S.sel_img);
  cairo_surface_t *d = surf_new(S.sw, S.sh);
  cairo_t *cr = cairo_create(d);
  cairo_scale(cr, (double)S.sw / w, (double)S.sh / h);
  cairo_set_source_surface(cr, S.sel_img, 0, 0);
  cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
  cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
  cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
  cairo_paint(cr);
  cairo_destroy(cr);
  return d;
}

static void commit_sel(void) {
  if (S.floating) {
    cairo_surface_t *s = sel_scaled();
    surf_put(S.img, s, S.sx, S.sy, CAIRO_OPERATOR_OVER);
    cairo_surface_destroy(s);
    touch(S.sx, S.sy, S.sx + S.sw, S.sy + S.sh);
    drop_floating();
    op_end();
  }
  S.sel = S.moving = S.marquee = FALSE;
  gtk_widget_queue_draw(S.canvas);
}

/* Whole-image operation (rotate, crop, resize): the whole image is stored. */
static void replace_image(cairo_surface_t *n) {
  commit_sel();
  Undo *u = g_new0(Undo, 1);
  u->full = TRUE;
  u->before = S.img;
  u->after = surf_copy(n);
  S.img = NULL;
  set_image(n);
  push_undo(u);
}

static void undo_apply(Undo *u, gboolean back) {
  cairo_surface_t *s = back ? u->before : u->after;
  if (u->full) set_image(surf_copy(s));
  else {
    surf_put(S.img, s, u->x, u->y, CAIRO_OPERATOR_SOURCE);
    touch(u->x, u->y, u->x + cairo_image_surface_get_width(s), u->y + cairo_image_surface_get_height(s));
  }
}

static void do_undo(void) {
  if (S.drawing || gtk_widget_get_visible(S.text_pop)) return;
  commit_sel();
  if (!S.undo->len) return;
  Undo *u = g_ptr_array_steal_index(S.undo, S.undo->len - 1);
  S.undo_bytes -= undo_size(u);
  undo_apply(u, TRUE);
  g_ptr_array_add(S.redo, u);
  set_modified(TRUE);
}

static void do_redo(void) {
  if (S.drawing || gtk_widget_get_visible(S.text_pop) || !S.redo->len) return;
  commit_sel();
  Undo *u = g_ptr_array_steal_index(S.redo, S.redo->len - 1);
  undo_apply(u, FALSE);
  g_ptr_array_add(S.undo, u);
  S.undo_bytes += undo_size(u);
  set_modified(TRUE);
}

/* ---------- drawing tools ---------- */

static cairo_t *ctx(const GdkRGBA *c) {
  cairo_t *cr = cairo_create(S.img);
  cairo_set_antialias(cr, CAIRO_ANTIALIAS_NONE);
  gdk_cairo_set_source_rgba(cr, c);
  return cr;
}

static void pencil_line(int x0, int y0, int x1, int y1) {
  guint32 c = rgba_px(&S.col[S.btn]);
  cairo_surface_flush(S.img);
  guint32 *p = (guint32 *)cairo_image_surface_get_data(S.img);
  int st = cairo_image_surface_get_stride(S.img) / 4;
  int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1, dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1, e = dx + dy;
  for (int x = x0, y = y0;;) {
    if (x >= 0 && y >= 0 && x < S.W && y < S.H) p[y * st + x] = c;
    if (x == x1 && y == y1) break;
    int e2 = 2 * e;
    if (e2 >= dy) { e += dy; x += sx; }
    if (e2 <= dx) { e += dx; y += sy; }
  }
  cairo_surface_mark_dirty(S.img);
  touch(MIN(x0, x1), MIN(y0, y1), MAX(x0, x1) + 1, MAX(y0, y1) + 1);
}

static void stroke_seg(int x0, int y0, int x1, int y1) {
  gboolean er = S.tool == T_ERASER;
  int w = S.size;
  cairo_t *cr = ctx(&S.col[er ? 1 : S.btn]);
  if (x0 == x1 && y0 == y1) {
    if (er) cairo_rectangle(cr, x0 - w / 2, y0 - w / 2, w, w);
    else cairo_arc(cr, x0 + .5, y0 + .5, w / 2.0, 0, 2 * G_PI);
    cairo_fill(cr);
  } else {
    cairo_set_line_width(cr, w);
    cairo_set_line_cap(cr, er ? CAIRO_LINE_CAP_SQUARE : CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, x0 + .5, y0 + .5);
    cairo_line_to(cr, x1 + .5, y1 + .5);
    cairo_stroke(cr);
  }
  cairo_destroy(cr);
  int r = w / 2 + 2;
  touch(MIN(x0, x1) - r, MIN(y0, y1) - r, MAX(x0, x1) + r + 1, MAX(y0, y1) + r + 1);
}

static void flood(int x, int y, guint32 nc) {
  cairo_surface_flush(S.img);
  guint32 *p = (guint32 *)cairo_image_surface_get_data(S.img);
  int st = cairo_image_surface_get_stride(S.img) / 4;
  guint32 oc = p[y * st + x];
  if (oc == nc) return;
  int x0 = x, x1 = x, y0 = y, y1 = y;
  GArray *stk = g_array_new(FALSE, FALSE, sizeof(int) * 2);
  int pt[2] = {x, y};
  g_array_append_val(stk, pt);
  while (stk->len) {
    int *q = &g_array_index(stk, int, (stk->len - 1) * 2);
    int cx = q[0], cy = q[1];
    g_array_set_size(stk, stk->len - 1);
    guint32 *row = p + cy * st;
    if (row[cx] != oc) continue;
    int l = cx, r = cx;
    while (l > 0 && row[l - 1] == oc) l--;
    while (r < S.W - 1 && row[r + 1] == oc) r++;
    for (int i = l; i <= r; i++) row[i] = nc;
    x0 = MIN(x0, l); x1 = MAX(x1, r); y0 = MIN(y0, cy); y1 = MAX(y1, cy);
    for (int ny = cy - 1; ny <= cy + 1; ny += 2) {
      if (ny < 0 || ny >= S.H) continue;
      guint32 *nr = p + ny * st;
      gboolean in = FALSE;
      for (int i = l; i <= r; i++) {
        if (nr[i] == oc) {
          if (!in) { int np[2] = {i, ny}; g_array_append_val(stk, np); in = TRUE; }
        } else in = FALSE;
      }
    }
  }
  g_array_free(stk, TRUE);
  cairo_surface_mark_dirty(S.img);
  touch(x0, y0, x1 + 1, y1 + 1);
}

static void restore_prev(void) {
  if (!S.prev) return;
  int x0 = MAX(S.px0, 0), y0 = MAX(S.py0, 0), x1 = MIN(S.px1, S.W), y1 = MIN(S.py1, S.H);
  if (x0 < x1 && y0 < y1) {
    cairo_t *cr = cairo_create(S.img);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_surface(cr, S.snap, 0, 0);
    cairo_rectangle(cr, x0, y0, x1 - x0, y1 - y0);
    cairo_fill(cr);
    cairo_destroy(cr);
    touch(x0, y0, x1, y1);
  }
  S.prev = FALSE;
}

/* Shapes are drawn straight onto the canvas: on every move the previous piece is restored first. */
static void draw_shape(int x1, int y1, gboolean shift) {
  restore_prev();
  int x0 = S.x0, y0 = S.y0, dx = x1 - x0, dy = y1 - y0;
  if (shift) {
    if (S.tool == T_LINE) {
      if (abs(dx) > 2 * abs(dy)) dy = 0;
      else if (abs(dy) > 2 * abs(dx)) dx = 0;
      else { int d = MAX(abs(dx), abs(dy)); dx = dx < 0 ? -d : d; dy = dy < 0 ? -d : d; }
    } else {
      int d = MAX(abs(dx), abs(dy));
      dx = dx < 0 ? -d : d; dy = dy < 0 ? -d : d;
    }
    x1 = x0 + dx; y1 = y0 + dy;
  }
  const GdkRGBA *out = &S.col[S.btn], *fill = &S.col[1 - S.btn];
  cairo_t *cr = ctx(out);
  cairo_set_line_width(cr, S.size);
  double l = MIN(x0, x1), t = MIN(y0, y1), w = abs(dx), h = abs(dy);
  if (S.tool == T_LINE || w == 0 || h == 0) {
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_move_to(cr, x0 + .5, y0 + .5);
    cairo_line_to(cr, x1 + .5, y1 + .5);
    cairo_stroke(cr);
  } else {
    if (S.tool == T_RECT) {
      cairo_set_line_join(cr, CAIRO_LINE_JOIN_MITER);
      cairo_rectangle(cr, l + .5, t + .5, w, h);
    } else {
      cairo_save(cr);
      cairo_translate(cr, l + .5 + w / 2, t + .5 + h / 2);
      cairo_scale(cr, w / 2, h / 2);
      cairo_arc(cr, 0, 0, 1, 0, 2 * G_PI);
      cairo_restore(cr);
    }
    if (S.mode >= 1) {
      gdk_cairo_set_source_rgba(cr, S.mode == 2 ? out : fill);
      cairo_fill_preserve(cr);
    }
    if (S.mode <= 1) {
      gdk_cairo_set_source_rgba(cr, out);
      cairo_stroke(cr);
    }
  }
  cairo_destroy(cr);
  int r = S.size / 2 + 2;
  S.px0 = (int)MIN(x0, x1) - r; S.py0 = (int)MIN(y0, y1) - r;
  S.px1 = (int)MAX(x0, x1) + r + 1; S.py1 = (int)MAX(y0, y1) + r + 1;
  S.prev = TRUE;
  touch(S.px0, S.py0, S.px1, S.py1);
}

/* ---------- selection and clipboard ---------- */

static void lift(void) {
  op_begin();
  S.sel_img = surf_crop(S.img, S.sx, S.sy, S.sw, S.sh);
  cairo_t *cr = ctx(&S.col[1]);
  cairo_rectangle(cr, S.sx, S.sy, S.sw, S.sh);
  cairo_fill(cr);
  cairo_destroy(cr);
  touch(S.sx, S.sy, S.sx + S.sw, S.sy + S.sh);
  S.sel_tex = surf_texture(S.sel_img);
  S.floating = TRUE;
}

static void set_tool(int t) {
  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(S.tool_btn[t]), TRUE);
}

static void select_all(void) {
  set_tool(T_SELECT);
  commit_sel();
  S.sel = TRUE;
  S.sx = S.sy = 0; S.sw = S.W; S.sh = S.H;
  gtk_widget_queue_draw(S.canvas);
  update_status();
}

static void delete_sel(void) {
  if (S.floating) {
    drop_floating();
    op_end();
  } else if (S.sel) {
    op_begin();
    cairo_t *cr = ctx(&S.col[1]);
    cairo_rectangle(cr, S.sx, S.sy, S.sw, S.sh);
    cairo_fill(cr);
    cairo_destroy(cr);
    touch(S.sx, S.sy, S.sx + S.sw, S.sy + S.sh);
    op_end();
  }
  S.sel = S.moving = FALSE;
  gtk_widget_queue_draw(S.canvas);
  update_status();
}

static gboolean copy_sel(void) {
  if (!S.sel) return FALSE;
  cairo_surface_t *c = S.floating ? sel_scaled() : surf_crop(S.img, S.sx, S.sy, S.sw, S.sh);
  GdkTexture *t = surf_texture(c);
  cairo_surface_destroy(c);
  gdk_clipboard_set_texture(gtk_widget_get_clipboard(S.win), t);
  g_object_unref(t);
  return TRUE;
}

static void paste_done(GObject *src, GAsyncResult *res, gpointer _) {
  GdkTexture *t = gdk_clipboard_read_texture_finish(GDK_CLIPBOARD(src), res, NULL);
  if (!t) return;
  cairo_surface_t *s = texture_surf(t, TRUE);
  g_object_unref(t);
  set_tool(T_SELECT);
  commit_sel();
  int w = cairo_image_surface_get_width(s), h = cairo_image_surface_get_height(s);
  if (w > S.W || h > S.H) {
    cairo_surface_t *n = surf_solid(MAX(w, S.W), MAX(h, S.H), &S.col[1]);
    surf_put(n, S.img, 0, 0, CAIRO_OPERATOR_SOURCE);
    replace_image(n);
  }
  GtkAdjustment *ha = gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(S.scroll));
  GtkAdjustment *va = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(S.scroll));
  op_begin();
  S.sel_img = s;
  S.sel_tex = surf_texture(s);
  S.sw = w; S.sh = h;
  S.sx = CLAMP((int)((gtk_adjustment_get_value(ha) - MARGIN) / S.zoom), 0, S.W - w);
  S.sy = CLAMP((int)((gtk_adjustment_get_value(va) - MARGIN) / S.zoom), 0, S.H - h);
  S.floating = S.sel = TRUE;
  gtk_widget_queue_draw(S.canvas);
  update_status();
}

static void paste(void) {
  gdk_clipboard_read_texture_async(gtk_widget_get_clipboard(S.win), NULL, paste_done, NULL);
}

/* ---------- text ---------- */

static void open_text(int ix, int iy, double wx, double wy) {
  S.text_x = ix; S.text_y = iy; S.text_btn = S.btn;
  GdkRectangle r = {(int)wx, (int)wy, 1, 1};
  gtk_popover_set_pointing_to(GTK_POPOVER(S.text_pop), &r);
  gtk_editable_set_text(GTK_EDITABLE(S.text_entry), "");
  gtk_popover_popup(GTK_POPOVER(S.text_pop));
  gtk_widget_grab_focus(S.text_entry);
}

static void text_activate(GtkEntry *e, gpointer _) {
  const char *txt = gtk_editable_get_text(GTK_EDITABLE(e));
  if (*txt) {
    op_begin();
    cairo_t *cr = cairo_create(S.img);
    gdk_cairo_set_source_rgba(cr, &S.col[S.text_btn]);
    PangoLayout *l = pango_cairo_create_layout(cr);
    pango_layout_set_font_description(l, gtk_font_dialog_button_get_font_desc(GTK_FONT_DIALOG_BUTTON(S.font_btn)));
    pango_layout_set_text(l, txt, -1);
    cairo_move_to(cr, S.text_x, S.text_y);
    pango_cairo_show_layout(cr, l);
    PangoRectangle ink, log;
    pango_layout_get_pixel_extents(l, &ink, &log);
    g_object_unref(l);
    cairo_destroy(cr);
    int x0 = MIN(ink.x, log.x), y0 = MIN(ink.y, log.y);
    int x1 = MAX(ink.x + ink.width, log.x + log.width), y1 = MAX(ink.y + ink.height, log.y + log.height);
    touch(S.text_x + x0 - 2, S.text_y + y0 - 2, S.text_x + x1 + 2, S.text_y + y1 + 2);
    op_end();
  }
  gtk_popover_popdown(GTK_POPOVER(S.text_pop));
}

/* ---------- canvas widget ---------- */

#define QP_TYPE_CANVAS (qp_canvas_get_type())
G_DECLARE_FINAL_TYPE(QpCanvas, qp_canvas, QP, CANVAS, GtkWidget)
struct _QpCanvas { GtkWidget parent; };
G_DEFINE_TYPE(QpCanvas, qp_canvas, GTK_TYPE_WIDGET)

static void canvas_measure(GtkWidget *w, GtkOrientation o, int for_size, int *min, int *nat, int *mb, int *nb) {
  int v = (int)ceil((o == GTK_ORIENTATION_HORIZONTAL ? S.W : S.H) * S.zoom) + HANDLE;
  *min = *nat = v;
  *mb = *nb = -1;
}

static void border(GtkSnapshot *s, graphene_rect_t r, GdkRGBA c) {
  GskRoundedRect rr;
  gsk_rounded_rect_init_from_rect(&rr, &r, 0);
  float w[4] = {1, 1, 1, 1};
  GdkRGBA cs[4] = {c, c, c, c};
  gtk_snapshot_append_border(s, &rr, w, cs);
}

static void canvas_snapshot(GtkWidget *w, GtkSnapshot *s) {
  double z = S.zoom;
  tex_update();
  graphene_rect_t r = GRAPHENE_RECT_INIT(0, 0, S.W * z, S.H * z);
  GskScalingFilter f = z >= 1 ? GSK_SCALING_FILTER_NEAREST : GSK_SCALING_FILTER_TRILINEAR;
  gtk_snapshot_append_scaled_texture(s, S.tex, f, &r);
  if (S.floating) {
    gtk_snapshot_push_clip(s, &r);
    graphene_rect_t fr = GRAPHENE_RECT_INIT(S.sx * z, S.sy * z, S.sw * z, S.sh * z);
    gtk_snapshot_append_scaled_texture(s, S.sel_tex, f, &fr);
    gtk_snapshot_pop(s);
  }
  if ((S.sel || S.marquee) && S.sw > 0 && S.sh > 0) {
    graphene_rect_t m = GRAPHENE_RECT_INIT(S.sx * z, S.sy * z, S.sw * z, S.sh * z);
    border(s, m, (GdkRGBA){1, 1, 1, 1});
    graphene_rect_inset(&m, -1, -1);
    border(s, m, (GdkRGBA){0, 0, 0, 1});
  }
  if (sel_handles_shown())
    for (int i = 0; i < 8; i++) {
      double hx, hy;
      sel_handle_pos(SEL_HANDLES[i], &hx, &hy);
      graphene_rect_t hr = GRAPHENE_RECT_INIT(hx - 3, hy - 3, 7, 7);
      gtk_snapshot_append_color(s, &(GdkRGBA){1, 1, 1, 1}, &hr);
      border(s, hr, (GdkRGBA){0, 0, 0, 1});
    }
  GdkRGBA fg;
  gtk_widget_get_color(w, &fg);
  float hw = S.W * z, hh = S.H * z, k = HANDLE - 2;
  gtk_snapshot_append_color(s, &fg, &GRAPHENE_RECT_INIT(hw + 1, hh + 1, k, k));
  gtk_snapshot_append_color(s, &fg, &GRAPHENE_RECT_INIT(hw + 1, hh / 2 - k / 2, k, k));
  gtk_snapshot_append_color(s, &fg, &GRAPHENE_RECT_INIT(hw / 2 - k / 2, hh + 1, k, k));
  if (S.resize) border(s, GRAPHENE_RECT_INIT(0, 0, S.rw * z, S.rh * z), fg);
}

static void qp_canvas_class_init(QpCanvasClass *k) {
  GTK_WIDGET_CLASS(k)->measure = canvas_measure;
  GTK_WIDGET_CLASS(k)->snapshot = canvas_snapshot;
}
static void qp_canvas_init(QpCanvas *c) {}

static int hit_handle(double x, double y) {
  double hw = S.W * S.zoom, hh = S.H * S.zoom, k = HANDLE + 3;
  gboolean rx = x >= hw - 2 && x <= hw + k, by = y >= hh - 2 && y <= hh + k;
  if (rx && by) return R_W | R_H;
  if (rx && fabs(y - hh / 2) <= k) return R_W;
  if (by && fabs(x - hw / 2) <= k) return R_H;
  return 0;
}

/* Selection handles: corners and edge midpoints, just outside the marquee. */
static gboolean sel_handles_shown(void) {
  return S.tool == T_SELECT && S.sel && !S.marquee && S.sw > 0 && S.sh > 0;
}

static void sel_handle_pos(int h, double *x, double *y) {
  double z = S.zoom, l = S.sx * z - 1, t = S.sy * z - 1, r = (S.sx + S.sw) * z + 1, b = (S.sy + S.sh) * z + 1;
  *x = h & H_L ? l : h & H_R ? r : (l + r) / 2;
  *y = h & H_T ? t : h & H_B ? b : (t + b) / 2;
}

static int sel_handle_at(double x, double y) {
  if (!sel_handles_shown()) return 0;
  for (int i = 0; i < 8; i++) {
    double hx, hy;
    sel_handle_pos(SEL_HANDLES[i], &hx, &hy);
    if (fabs(x - hx) <= 6 && fabs(y - hy) <= 6) return SEL_HANDLES[i];
  }
  return 0;
}

/* Drag of a selection handle to (px, py) in image coordinates; Shift on a corner keeps the proportions. */
static void sel_resize(double px, double py, gboolean keep) {
  int h = S.shandle, x0 = S.ax, y0 = S.ay, x1 = S.ax + S.aw, y1 = S.ay + S.ah;
  int ix = (int)lround(px), iy = (int)lround(py);
  if (h & H_L) x0 = MIN(ix, x1 - 1);
  if (h & H_R) x1 = MAX(ix, x0 + 1);
  if (h & H_T) y0 = MIN(iy, y1 - 1);
  if (h & H_B) y1 = MAX(iy, y0 + 1);
  if (keep && (h & (H_L | H_R)) && (h & (H_T | H_B))) {
    double k = MAX((double)(x1 - x0) / S.aw, (double)(y1 - y0) / S.ah);
    int w = MAX(1, (int)lround(S.aw * k)), hh = MAX(1, (int)lround(S.ah * k));
    if (h & H_L) x0 = x1 - w; else x1 = x0 + w;
    if (h & H_T) y0 = y1 - hh; else y1 = y0 + hh;
  }
  S.sx = x0; S.sy = y0;
  S.sw = MIN(x1 - x0, 30000); S.sh = MIN(y1 - y0, 30000);
  gtk_widget_queue_draw(S.canvas);
}

static gboolean in_sel(int ix, int iy) {
  return S.sel && ix >= S.sx && iy >= S.sy && ix < S.sx + S.sw && iy < S.sy + S.sh;
}

static void update_cursor(void) {
  const char *c = "crosshair";
  int sh = S.shandle ? S.shandle : S.resize ? 0 : sel_handle_at(S.mx, S.my);
  int h = sh ? 0 : S.resize ? S.resize : hit_handle(S.mx, S.my);
  if (sh) {
    static const char *names[16] = {
      [H_L | H_T] = "nw-resize", [H_T] = "n-resize", [H_R | H_T] = "ne-resize", [H_R] = "e-resize",
      [H_R | H_B] = "se-resize", [H_B] = "s-resize", [H_L | H_B] = "sw-resize", [H_L] = "w-resize",
    };
    c = names[sh];
  } else if (h == (R_W | R_H)) c = "se-resize";
  else if (h == R_W) c = "e-resize";
  else if (h == R_H) c = "s-resize";
  else if (S.tool == T_SELECT && in_sel((int)floor(S.mx / S.zoom), (int)floor(S.my / S.zoom))) c = "move";
  else if (S.tool == T_TEXT) c = "text";
  if (c == S.cursor) return;
  S.cursor = c;
  gtk_widget_set_cursor_from_name(S.canvas, c);
}

static void set_marquee(int ix, int iy) {
  int a = CLAMP(S.x0, 0, S.W - 1), b = CLAMP(S.y0, 0, S.H - 1);
  ix = CLAMP(ix, 0, S.W - 1); iy = CLAMP(iy, 0, S.H - 1);
  S.sx = MIN(a, ix); S.sy = MIN(b, iy);
  S.sw = abs(ix - a) + 1; S.sh = abs(iy - b) + 1;
}

static void drag_begin(GtkGestureDrag *g, double x, double y, gpointer _) {
  int b = gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(g));
  if ((b != 1 && b != 3) || gtk_widget_get_visible(S.text_pop)) {
    gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_DENIED);
    return;
  }
  S.btn = b == 3;
  int ix = (int)floor(x / S.zoom), iy = (int)floor(y / S.zoom);
  gboolean in = ix >= 0 && iy >= 0 && ix < S.W && iy < S.H;
  S.x0 = S.lx = ix; S.y0 = S.ly = iy;
  S.drawing = TRUE;
  int sh = sel_handle_at(x, y);
  if (sh) {
    if (!S.floating) lift();
    S.shandle = sh;
    S.ax = S.sx; S.ay = S.sy; S.aw = S.sw; S.ah = S.sh;
    return;
  }
  if ((S.resize = hit_handle(x, y))) {
    commit_sel();
    S.rw = S.W; S.rh = S.H;
    return;
  }
  switch (S.tool) {
  case T_SELECT:
    if (in_sel(ix, iy)) {
      if (!S.floating) lift();
      S.moving = TRUE;
      S.ox = ix - S.sx; S.oy = iy - S.sy;
    } else {
      commit_sel();
      S.marquee = TRUE;
      S.sw = S.sh = 0;
    }
    gtk_widget_queue_draw(S.canvas);
    break;
  case T_PENCIL: op_begin(); pencil_line(ix, iy, ix, iy); break;
  case T_BRUSH: case T_ERASER: op_begin(); stroke_seg(ix, iy, ix, iy); break;
  case T_FILL:
    if (in) { op_begin(); flood(ix, iy, rgba_px(&S.col[S.btn])); op_end(); }
    S.drawing = FALSE;
    break;
  case T_PICKER:
    if (in) {
      cairo_surface_flush(S.img);
      guint32 p = ((guint32 *)cairo_image_surface_get_data(S.img))[iy * cairo_image_surface_get_stride(S.img) / 4 + ix];
      S.col[S.btn] = (GdkRGBA){((p >> 16) & 255) / 255.0, ((p >> 8) & 255) / 255.0, (p & 255) / 255.0, 1};
      gtk_widget_queue_draw(S.swatch[S.btn]);
    }
    S.drawing = FALSE;
    break;
  case T_TEXT:
    S.drawing = FALSE;
    if (in) open_text(ix, iy, x, y);
    break;
  default: op_begin(); S.prev = FALSE; draw_shape(ix, iy, FALSE); break;
  }
  update_status();
}

static void drag_update(GtkGestureDrag *g, double ox, double oy, gpointer _) {
  if (!S.drawing) return;
  double sx, sy;
  gtk_gesture_drag_get_start_point(g, &sx, &sy);
  double x = sx + ox, y = sy + oy;
  S.mx = x; S.my = y;
  int ix = (int)floor(x / S.zoom), iy = (int)floor(y / S.zoom);
  if (S.resize) {
    if (S.resize & R_W) S.rw = CLAMP((int)lround(x / S.zoom), 1, 30000);
    if (S.resize & R_H) S.rh = CLAMP((int)lround(y / S.zoom), 1, 30000);
    gtk_widget_queue_draw(S.canvas);
    update_status();
    return;
  }
  gboolean shift = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(g)) & GDK_SHIFT_MASK;
  if (S.shandle) {
    sel_resize(x / S.zoom, y / S.zoom, shift);
    update_status();
    return;
  }
  switch (S.tool) {
  case T_SELECT:
    if (S.moving) { S.sx = ix - S.ox; S.sy = iy - S.oy; }
    else set_marquee(ix, iy);
    gtk_widget_queue_draw(S.canvas);
    break;
  case T_PENCIL: pencil_line(S.lx, S.ly, ix, iy); break;
  case T_BRUSH: case T_ERASER: stroke_seg(S.lx, S.ly, ix, iy); break;
  case T_LINE: case T_RECT: case T_ELLIPSE: draw_shape(ix, iy, shift); break;
  }
  S.lx = ix; S.ly = iy;
  update_status();
}

static void drag_end(GtkGestureDrag *g, double ox, double oy, gpointer _) {
  if (!S.drawing) return;
  drag_update(g, ox, oy, NULL);
  S.drawing = FALSE;
  if (S.resize) {
    int w = S.rw, h = S.rh;
    S.resize = 0;
    if (w != S.W || h != S.H) {
      cairo_surface_t *n = surf_solid(w, h, &S.col[1]);
      surf_put(n, S.img, 0, 0, CAIRO_OPERATOR_SOURCE);
      replace_image(n);
    }
    gtk_widget_queue_draw(S.canvas);
    update_status();
    return;
  }
  if (S.shandle) {
    S.shandle = 0;
    S.cursor = NULL;
    update_cursor();
  } else if (S.tool == T_SELECT) {
    if (S.moving) S.moving = FALSE;
    else {
      S.marquee = FALSE;
      S.sel = S.lx != S.x0 || S.ly != S.y0;
    }
    gtk_widget_queue_draw(S.canvas);
  } else {
    S.prev = FALSE;
    op_end();
  }
  update_status();
}

static void motion(GtkEventControllerMotion *m, double x, double y, gpointer _) {
  S.mx = x; S.my = y; S.hover = TRUE;
  update_cursor();
  update_status();
}

static void leave(GtkEventControllerMotion *m, gpointer _) {
  S.hover = FALSE;
  update_status();
}

/* ---------- zoom ---------- */

static const double ZL[] = {.125, .25, .5, 1, 2, 3, 4, 6, 8, 12, 16, 24, 32};

static void set_zoom(double nz, double ax, double ay) {
  GtkAdjustment *h = gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(S.scroll));
  GtkAdjustment *v = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(S.scroll));
  double vx = ax + MARGIN - gtk_adjustment_get_value(h), vy = ay + MARGIN - gtk_adjustment_get_value(v);
  double ix = ax / S.zoom, iy = ay / S.zoom;
  S.zoom = nz;
  gtk_widget_queue_resize(S.canvas);
  gtk_adjustment_set_upper(h, ceil(S.W * nz) + HANDLE + 2 * MARGIN);
  gtk_adjustment_set_upper(v, ceil(S.H * nz) + HANDLE + 2 * MARGIN);
  gtk_adjustment_set_value(h, ix * nz + MARGIN - vx);
  gtk_adjustment_set_value(v, iy * nz + MARGIN - vy);
  S.cursor = NULL;
  update_status();
}

static void zoom_step(int dir, double ax, double ay) {
  int n = G_N_ELEMENTS(ZL), i = 0;
  while (i < n - 1 && ZL[i] < S.zoom - 1e-9) i++;
  if (dir > 0 && ZL[i] <= S.zoom + 1e-9) i++;
  else if (dir < 0) i--;
  if (i >= 0 && i < n) set_zoom(ZL[i], ax, ay);
}

static void zoom_center(int dir) {
  GtkAdjustment *h = gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(S.scroll));
  GtkAdjustment *v = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(S.scroll));
  double ax = gtk_adjustment_get_value(h) + gtk_adjustment_get_page_size(h) / 2 - MARGIN;
  double ay = gtk_adjustment_get_value(v) + gtk_adjustment_get_page_size(v) / 2 - MARGIN;
  ax = CLAMP(ax, 0, S.W * S.zoom); ay = CLAMP(ay, 0, S.H * S.zoom);
  if (dir) zoom_step(dir, ax, ay);
  else set_zoom(1, ax, ay);
}

static gboolean scroll_cb(GtkEventControllerScroll *c, double dx, double dy, gpointer _) {
  if (!(gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(c)) & GDK_CONTROL_MASK)) return FALSE;
  if (dy) zoom_step(dy < 0 ? 1 : -1, S.mx, S.my);
  return TRUE;
}

/* ---------- file ---------- */

static void error_dialog(const char *what, GError *e) {
  GtkAlertDialog *a = gtk_alert_dialog_new("%s", what);
  if (e) gtk_alert_dialog_set_detail(a, e->message);
  gtk_alert_dialog_show(a, GTK_WINDOW(S.win));
  g_object_unref(a);
}

static void new_image(void) {
  commit_sel();
  GdkRGBA white = {1, 1, 1, 1};
  set_image(surf_solid(NEW_W, NEW_H, &white));
  g_clear_object(&S.file);
  clear_history();
  S.modified = TRUE;
  set_modified(FALSE);
}

static gboolean load_file(GFile *f) {
  GError *e = NULL;
  GdkTexture *t = gdk_texture_new_from_file(f, &e);
  if (!t) {
    error_dialog(_("Could not open the image"), e);
    g_error_free(e);
    return FALSE;
  }
  commit_sel();
  set_image(texture_surf(t, FALSE));
  g_object_unref(t);
  g_set_object(&S.file, f);
  clear_history();
  S.modified = TRUE;
  set_modified(FALSE);
  return TRUE;
}

static gboolean write_file(GFile *f, GError **e) {
  commit_sel();
  char *path = g_file_get_path(f);
  const char *dot = strrchr(path, '.');
  char *ext = g_ascii_strdown(dot ? dot + 1 : "png", -1);
  gboolean ok;
  cairo_surface_flush(S.img);
  if (!strcmp(ext, "png")) {
    cairo_status_t st = cairo_surface_write_to_png(S.img, path);
    ok = st == CAIRO_STATUS_SUCCESS;
    if (!ok) g_set_error(e, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", cairo_status_to_string(st));
  } else {
    const char *type = !strcmp(ext, "jpg") || !strcmp(ext, "jpeg") ? "jpeg"
                       : !strcmp(ext, "tif") || !strcmp(ext, "tiff") ? "tiff" : ext;
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    GdkPixbuf *pb = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, S.W, S.H);
    guchar *d = gdk_pixbuf_get_pixels(pb);
    int ds = gdk_pixbuf_get_rowstride(pb), ss = cairo_image_surface_get_stride(S.img);
    const guchar *src = cairo_image_surface_get_data(S.img);
    for (int y = 0; y < S.H; y++)
      for (int x = 0; x < S.W; x++) {
        const guchar *s = src + y * ss + x * 4;
        guchar *o = d + y * ds + x * 3;
        o[0] = s[2]; o[1] = s[1]; o[2] = s[0];
      }
    ok = !strcmp(type, "jpeg") ? gdk_pixbuf_save(pb, path, type, e, "quality", "95", NULL)
                               : gdk_pixbuf_save(pb, path, type, e, NULL);
    g_object_unref(pb);
    G_GNUC_END_IGNORE_DEPRECATIONS
  }
  g_free(ext);
  g_free(path);
  return ok;
}

static void run_pending(void);

static void save_to(GFile *f) {
  GError *e = NULL;
  if (!write_file(f, &e)) {
    error_dialog(_("Could not save the image"), e);
    g_clear_error(&e);
    S.pending = P_NONE;
    return;
  }
  g_set_object(&S.file, f);
  S.modified = TRUE;
  set_modified(FALSE);
  run_pending();
}

static void save_as_done(GObject *src, GAsyncResult *res, gpointer _) {
  GFile *f = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(src), res, NULL);
  if (!f) { S.pending = P_NONE; return; }
  char *base = g_file_get_basename(f);
  if (!strchr(base, '.')) {
    char *n = g_strconcat(base, ".png", NULL);
    GFile *f2 = g_file_get_child(g_file_get_parent(f), n);
    g_object_unref(f);
    f = f2;
    g_free(n);
  }
  g_free(base);
  save_to(f);
  g_object_unref(f);
}

static GtkFileDialog *file_dialog(const char *title) {
  GtkFileDialog *d = gtk_file_dialog_new();
  gtk_file_dialog_set_title(d, title);
  GtkFileFilter *ff = gtk_file_filter_new();
  gtk_file_filter_set_name(ff, _("Images"));
  gtk_file_filter_add_mime_type(ff, "image/*");
  gtk_file_dialog_set_default_filter(d, ff);
  g_object_unref(ff);
  return d;
}

static void save_as(void) {
  GtkFileDialog *d = file_dialog(_("Save As"));
  if (S.file) gtk_file_dialog_set_initial_file(d, S.file);
  else gtk_file_dialog_set_initial_name(d, _("Untitled.png"));
  gtk_file_dialog_save(d, GTK_WINDOW(S.win), NULL, save_as_done, NULL);
  g_object_unref(d);
}

static void save(void) {
  if (S.file) save_to(S.file);
  else save_as();
}

static void open_done(GObject *src, GAsyncResult *res, gpointer _) {
  GFile *f = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(src), res, NULL);
  if (!f) return;
  load_file(f);
  g_object_unref(f);
}

static void run_pending(void) {
  int p = S.pending;
  S.pending = P_NONE;
  if (p == P_NEW) new_image();
  else if (p == P_OPEN) {
    if (S.pending_file) {
      load_file(S.pending_file);
      g_clear_object(&S.pending_file);
    } else {
      GtkFileDialog *d = file_dialog(_("Open Image"));
      gtk_file_dialog_open(d, GTK_WINDOW(S.win), NULL, open_done, NULL);
      g_object_unref(d);
    }
  } else if (p == P_CLOSE) {
    S.modified = FALSE;
    gtk_window_destroy(GTK_WINDOW(S.win));
  }
}

static void ask_done(GObject *src, GAsyncResult *res, gpointer _) {
  int i = gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(src), res, NULL);
  if (i == 1) run_pending();
  else if (i == 2) save();
  else { S.pending = P_NONE; g_clear_object(&S.pending_file); }
}

static void ask_then(int p) {
  S.pending = p;
  commit_sel();
  if (!S.modified) { run_pending(); return; }
  char *name = S.file ? g_file_get_basename(S.file) : g_strdup(_("Untitled"));
  GtkAlertDialog *a = gtk_alert_dialog_new(_("Save changes to “%s”?"), name);
  g_free(name);
  const char *btns[] = {_("Cancel"), _("Don’t Save"), _("Save"), NULL};
  gtk_alert_dialog_set_buttons(a, btns);
  gtk_alert_dialog_set_cancel_button(a, 0);
  gtk_alert_dialog_set_default_button(a, 2);
  gtk_alert_dialog_choose(a, GTK_WINDOW(S.win), NULL, ask_done, NULL);
  g_object_unref(a);
}

static gboolean close_request(GtkWindow *w, gpointer _) {
  if (!S.modified) return FALSE;
  ask_then(P_CLOSE);
  return TRUE;
}

static gboolean on_drop(GtkDropTarget *t, const GValue *v, double x, double y, gpointer _) {
  GSList *l = gdk_file_list_get_files(g_value_get_boxed(v));
  if (!l) return FALSE;
  g_set_object(&S.pending_file, l->data);
  g_slist_free(l);
  ask_then(P_OPEN);
  return TRUE;
}

/* ---------- whole image ---------- */

static void transform(int kind) { /* 0 rotate right, 1 rotate left, 2 flip horizontally, 3 flip vertically */
  commit_sel();
  gboolean rot = kind < 2;
  int w = rot ? S.H : S.W, h = rot ? S.W : S.H;
  cairo_surface_t *n = surf_new(w, h);
  cairo_t *cr = cairo_create(n);
  switch (kind) {
  case 0: cairo_translate(cr, w, 0); cairo_rotate(cr, G_PI / 2); break;
  case 1: cairo_translate(cr, 0, h); cairo_rotate(cr, -G_PI / 2); break;
  case 2: cairo_translate(cr, w, 0); cairo_scale(cr, -1, 1); break;
  case 3: cairo_translate(cr, 0, h); cairo_scale(cr, 1, -1); break;
  }
  cairo_set_source_surface(cr, S.img, 0, 0);
  cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
  cairo_paint(cr);
  cairo_destroy(cr);
  replace_image(n);
}

static void crop(void) {
  if (!S.sel) return;
  int x = S.sx, y = S.sy, w = S.sw, h = S.sh;
  commit_sel();
  x = CLAMP(x, 0, S.W - 1); y = CLAMP(y, 0, S.H - 1);
  w = MIN(w, S.W - x); h = MIN(h, S.H - y);
  if (w > 0 && h > 0) replace_image(surf_crop(S.img, x, y, w, h));
}

/* ---------- actions ---------- */

#define ACT(n) static void act_##n(GSimpleAction *a, GVariant *p, gpointer u)
ACT(new) { ask_then(P_NEW); }
ACT(open) { ask_then(P_OPEN); }
ACT(save) { save(); }
ACT(saveas) { save_as(); }
ACT(undo) { do_undo(); }
ACT(redo) { do_redo(); }
ACT(crop) { crop(); }
ACT(rotr) { transform(0); }
ACT(rotl) { transform(1); }
ACT(fliph) { transform(2); }
ACT(flipv) { transform(3); }
ACT(zin) { zoom_center(1); }
ACT(zout) { zoom_center(-1); }
ACT(z1) { zoom_center(0); }
ACT(selall) { select_all(); }
ACT(copy) { copy_sel(); }
ACT(cut) { if (copy_sel()) delete_sel(); }
ACT(paste) { paste(); }
ACT(del) { delete_sel(); }
ACT(quit) { gtk_window_close(GTK_WINDOW(S.win)); }

static const GActionEntry actions[] = {
  {"new", act_new}, {"open", act_open}, {"save", act_save}, {"saveas", act_saveas},
  {"undo", act_undo}, {"redo", act_redo}, {"crop", act_crop}, {"rotr", act_rotr}, {"rotl", act_rotl},
  {"fliph", act_fliph}, {"flipv", act_flipv}, {"zin", act_zin}, {"zout", act_zout}, {"z1", act_z1},
  {"selall", act_selall}, {"copy", act_copy}, {"cut", act_cut}, {"paste", act_paste}, {"del", act_del},
  {"quit", act_quit},
};

/* Shortcuts the text entry needs too (Ctrl+A/C/X/V, Delete) go through here, after the entry. */
static gboolean key_pressed(GtkEventControllerKey *k, guint kv, guint code, GdkModifierType st, gpointer _) {
  gboolean ctrl = st & GDK_CONTROL_MASK;
  kv = gdk_keyval_to_lower(kv);
  if (kv == GDK_KEY_Escape && !ctrl) { commit_sel(); update_status(); return TRUE; }
  if ((kv == GDK_KEY_Delete || kv == GDK_KEY_KP_Delete) && !ctrl) { delete_sel(); return TRUE; }
  if (!ctrl) return FALSE;
  switch (kv) {
  case GDK_KEY_a: select_all(); return TRUE;
  case GDK_KEY_c: copy_sel(); return TRUE;
  case GDK_KEY_x: if (copy_sel()) delete_sel(); return TRUE;
  case GDK_KEY_v: paste(); return TRUE;
  }
  return FALSE;
}

/* ---------- interface ---------- */

static void icon_draw(GtkDrawingArea *a, cairo_t *cr, int w, int h, gpointer d) {
  GdkRGBA c;
  gtk_widget_get_color(GTK_WIDGET(a), &c);
  gdk_cairo_set_source_rgba(cr, &c);
  cairo_set_line_width(cr, 1.5);
  cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
  cairo_translate(cr, (w - 18) / 2.0, (h - 18) / 2.0);
  switch (GPOINTER_TO_INT(d)) {
  case T_SELECT: {
    double dash[] = {2, 2};
    cairo_set_dash(cr, dash, 2, 0);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_BUTT);
    cairo_set_line_width(cr, 1);
    cairo_rectangle(cr, 2.5, 3.5, 13, 11);
    cairo_stroke(cr);
    break;
  }
  case T_PENCIL:
    cairo_set_line_width(cr, 3.5);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_BUTT);
    cairo_move_to(cr, 6, 12); cairo_line_to(cr, 15, 3); cairo_stroke(cr);
    cairo_move_to(cr, 2, 16); cairo_line_to(cr, 3.6, 11.2); cairo_line_to(cr, 6.8, 14.4);
    cairo_close_path(cr); cairo_fill(cr);
    break;
  case T_BRUSH:
    cairo_set_line_width(cr, 2);
    cairo_move_to(cr, 8.5, 9.5); cairo_line_to(cr, 15.5, 2.5); cairo_stroke(cr);
    cairo_move_to(cr, 2, 16); cairo_curve_to(cr, 2, 11, 5, 9.5, 7, 11); cairo_curve_to(cr, 8.5, 13, 7, 16, 2, 16);
    cairo_fill(cr);
    break;
  case T_ERASER:
    cairo_translate(cr, 9, 9); cairo_rotate(cr, -G_PI / 4);
    cairo_rectangle(cr, -7, -3.5, 14, 7); cairo_stroke(cr);
    cairo_rectangle(cr, -7, -3.5, 6, 7); cairo_fill(cr);
    break;
  case T_FILL:
    cairo_save(cr);
    cairo_translate(cr, 8, 9); cairo_rotate(cr, G_PI / 4);
    cairo_rectangle(cr, -4.5, -4.5, 9, 9); cairo_stroke(cr);
    cairo_restore(cr);
    cairo_move_to(cr, 15, 9.5); cairo_curve_to(cr, 17.5, 13, 17, 15, 15, 15);
    cairo_curve_to(cr, 13, 15, 12.5, 13, 15, 9.5); cairo_fill(cr);
    break;
  case T_PICKER:
    cairo_set_line_width(cr, 2.5);
    cairo_move_to(cr, 3, 15); cairo_line_to(cr, 11, 7); cairo_stroke(cr);
    cairo_arc(cr, 13, 5, 3.2, 0, 2 * G_PI); cairo_fill(cr);
    break;
  case T_TEXT:
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 16);
    cairo_move_to(cr, 3.5, 15.5); cairo_show_text(cr, "A");
    break;
  case T_LINE:
    cairo_set_line_width(cr, 2);
    cairo_move_to(cr, 3, 15); cairo_line_to(cr, 15, 3); cairo_stroke(cr);
    break;
  case T_RECT:
    cairo_rectangle(cr, 2.5, 4.5, 13, 9); cairo_stroke(cr);
    break;
  case T_ELLIPSE:
    cairo_save(cr); cairo_translate(cr, 9, 9); cairo_scale(cr, 7, 5);
    cairo_arc(cr, 0, 0, 1, 0, 2 * G_PI); cairo_restore(cr); cairo_stroke(cr);
    break;
  }
}

static void swatch_draw(GtkDrawingArea *a, cairo_t *cr, int w, int h, gpointer d) {
  gdk_cairo_set_source_rgba(cr, d);
  cairo_paint(cr);
  cairo_set_source_rgba(cr, 0, 0, 0, .45);
  cairo_set_line_width(cr, 1);
  cairo_rectangle(cr, .5, .5, w - 1, h - 1);
  cairo_stroke(cr);
}

static void tool_toggled(GtkToggleButton *b, gpointer d) {
  if (!gtk_toggle_button_get_active(b)) return;
  commit_sel();
  S.tool = GPOINTER_TO_INT(d);
  gtk_widget_set_visible(S.font_btn, S.tool == T_TEXT);
  gtk_widget_set_sensitive(S.mode_dd, S.tool == T_RECT || S.tool == T_ELLIPSE);
  S.cursor = NULL;
  update_cursor();
  update_status();
}

static void color_done(GObject *src, GAsyncResult *res, gpointer d) {
  GdkRGBA *c = gtk_color_dialog_choose_rgba_finish(GTK_COLOR_DIALOG(src), res, NULL);
  if (!c) return;
  int i = GPOINTER_TO_INT(d);
  S.col[i] = *c;
  S.col[i].alpha = 1;
  gdk_rgba_free(c);
  gtk_widget_queue_draw(S.swatch[i]);
}

static void edit_color(GtkButton *b, gpointer d) {
  GtkColorDialog *dlg = gtk_color_dialog_new();
  gtk_color_dialog_set_with_alpha(dlg, FALSE);
  gtk_color_dialog_set_title(dlg, GPOINTER_TO_INT(d) ? _("Color 2") : _("Color 1"));
  gtk_color_dialog_choose_rgba(dlg, GTK_WINDOW(S.win), &S.col[GPOINTER_TO_INT(d)], NULL, color_done, d);
  g_object_unref(dlg);
}

static void pal_pressed(GtkGestureClick *g, int n, double x, double y, gpointer d) {
  int i = gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(g)) == 3;
  S.col[i] = *(GdkRGBA *)d;
  gtk_widget_queue_draw(S.swatch[i]);
}

static void size_changed(GtkSpinButton *s, gpointer _) { S.size = gtk_spin_button_get_value_as_int(s); }
static void mode_changed(GObject *o, GParamSpec *p, gpointer _) { S.mode = gtk_drop_down_get_selected(GTK_DROP_DOWN(o)); }

static GtkWidget *drawn(int w, int h, GtkDrawingAreaDrawFunc f, gpointer d) {
  GtkWidget *a = gtk_drawing_area_new();
  gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(a), w);
  gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(a), h);
  gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(a), f, d, NULL);
  return a;
}

static GtkWidget *hbtn(const char *icon, const char *action, const char *tip) {
  GtkWidget *b = gtk_button_new_from_icon_name(icon);
  gtk_actionable_set_action_name(GTK_ACTIONABLE(b), action);
  gtk_widget_set_tooltip_text(b, tip);
  return b;
}

static GMenu *menu_section(GMenu *m, const char *const *items) {
  GMenu *s = g_menu_new();
  for (; *items; items += 3) {
    GMenuItem *it = g_menu_item_new(_(items[0]), items[1]);
    if (items[2]) g_menu_item_set_attribute(it, "accel", "s", items[2]);
    g_menu_append_item(s, it);
    g_object_unref(it);
  }
  g_menu_append_section(m, NULL, G_MENU_MODEL(s));
  g_object_unref(s);
  return m;
}

static const char *CSS =
  ".qp-bg { background-color: alpha(currentColor, 0.09); }"
  ".qp-tools button { padding: 4px; min-width: 0; min-height: 0; }"
  ".qp-pal { padding: 0; min-width: 0; min-height: 0; }"
  ".qp-status { font-size: 0.9em; padding: 3px 10px; }";

static void build_ui(void) {
  for (int i = 0; i < 20; i++)
    pal_rgba[i] = (GdkRGBA){(palette[i] >> 16) / 255.0, ((palette[i] >> 8) & 255) / 255.0, (palette[i] & 255) / 255.0, 1};
  S.col[0] = pal_rgba[0];
  S.col[1] = pal_rgba[10];
  S.size = 3;
  S.zoom = 1;
  S.dirty = cairo_region_create();
  S.undo = g_ptr_array_new_with_free_func(undo_free);
  S.redo = g_ptr_array_new_with_free_func(undo_free);

  GtkCssProvider *css = gtk_css_provider_new();
  gtk_css_provider_load_from_string(css, CSS);
  gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(css),
                                             GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  g_object_unref(css);

  g_action_map_add_action_entries(G_ACTION_MAP(S.app), actions, G_N_ELEMENTS(actions), NULL);
  static const char *const accels[][4] = {
    {"app.new", "<Control>n"}, {"app.open", "<Control>o"}, {"app.save", "<Control>s"},
    {"app.saveas", "<Control><Shift>s"}, {"app.undo", "<Control>z"}, {"app.redo", "<Control>y", "<Control><Shift>z"},
    {"app.crop", "<Control><Shift>x"}, {"app.rotr", "<Control>r"}, {"app.rotl", "<Control><Shift>r"},
    {"app.zin", "<Control>plus", "<Control>equal"}, {"app.zout", "<Control>minus"}, {"app.z1", "<Control>0"},
    {"app.quit", "<Control>q"},
  };
  for (guint i = 0; i < G_N_ELEMENTS(accels); i++)
    gtk_application_set_accels_for_action(S.app, accels[i][0], (const char *const *)&accels[i][1]);

  S.win = gtk_application_window_new(S.app);
  gtk_window_set_default_size(GTK_WINDOW(S.win), 1320, 880);
  gtk_window_set_icon_name(GTK_WINDOW(S.win), APP_ID);
  g_signal_connect(S.win, "close-request", G_CALLBACK(close_request), NULL);

  GtkWidget *hb = gtk_header_bar_new();
  gtk_header_bar_pack_start(GTK_HEADER_BAR(hb), hbtn("document-new-symbolic", "app.new", _("New (Ctrl+N)")));
  gtk_header_bar_pack_start(GTK_HEADER_BAR(hb), hbtn("document-open-symbolic", "app.open", _("Open (Ctrl+O)")));
  gtk_header_bar_pack_start(GTK_HEADER_BAR(hb), hbtn("document-save-symbolic", "app.save", _("Save (Ctrl+S)")));
  gtk_header_bar_pack_start(GTK_HEADER_BAR(hb), hbtn("edit-undo-symbolic", "app.undo", _("Undo (Ctrl+Z)")));
  gtk_header_bar_pack_start(GTK_HEADER_BAR(hb), hbtn("edit-redo-symbolic", "app.redo", _("Redo (Ctrl+Y)")));
  GMenu *m = g_menu_new();
  menu_section(m, (const char *const[]){N_("New"), "app.new", "<Control>n", N_("Open…"), "app.open", "<Control>o",
                                        N_("Save"), "app.save", "<Control>s", N_("Save As…"), "app.saveas",
                                        "<Control><Shift>s", NULL});
  menu_section(m, (const char *const[]){N_("Cut"), "app.cut", "<Control>x", N_("Copy"), "app.copy", "<Control>c",
                                        N_("Paste"), "app.paste", "<Control>v", N_("Select All"), "app.selall",
                                        "<Control>a", N_("Delete Selection"), "app.del", "Delete", NULL});
  menu_section(m, (const char *const[]){N_("Crop to Selection"), "app.crop", "<Control><Shift>x",
                                        N_("Rotate Right"), "app.rotr", "<Control>r", N_("Rotate Left"), "app.rotl",
                                        "<Control><Shift>r", N_("Flip Horizontally"), "app.fliph", NULL,
                                        N_("Flip Vertically"), "app.flipv", NULL, NULL});
  menu_section(m, (const char *const[]){N_("Zoom In"), "app.zin", "<Control>plus", N_("Zoom Out"), "app.zout",
                                        "<Control>minus", N_("Actual Size"), "app.z1", "<Control>0", NULL});
  menu_section(m, (const char *const[]){N_("Quit"), "app.quit", "<Control>q", NULL});
  GtkWidget *mb = gtk_menu_button_new();
  gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(mb), "open-menu-symbolic");
  gtk_menu_button_set_menu_model(GTK_MENU_BUTTON(mb), G_MENU_MODEL(m));
  g_object_unref(m);
  gtk_header_bar_pack_end(GTK_HEADER_BAR(hb), mb);
  gtk_window_set_titlebar(GTK_WINDOW(S.win), hb);

  /* toolbar */
  GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
  gtk_widget_set_margin_start(bar, 8); gtk_widget_set_margin_end(bar, 8);
  gtk_widget_set_margin_top(bar, 6); gtk_widget_set_margin_bottom(bar, 6);
  GtkWidget *grp = NULL;
  for (int t = 0; t < T_N; t++) {
    if (t == 0 || t == T_PENCIL || t == T_LINE) {
      grp = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
      gtk_widget_add_css_class(grp, "qp-tools");
      gtk_box_append(GTK_BOX(bar), grp);
    }
    GtkWidget *b = gtk_toggle_button_new();
    gtk_button_set_child(GTK_BUTTON(b), drawn(20, 20, icon_draw, GINT_TO_POINTER(t)));
    gtk_widget_add_css_class(b, "flat");
    gtk_widget_set_focus_on_click(b, FALSE);
    gtk_widget_set_tooltip_text(b, _(tool_tip[t]));
    if (t) gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(b), GTK_TOGGLE_BUTTON(S.tool_btn[0]));
    g_signal_connect(b, "toggled", G_CALLBACK(tool_toggled), GINT_TO_POINTER(t));
    gtk_box_append(GTK_BOX(grp), b);
    S.tool_btn[t] = b;
  }

  GtkWidget *spin = gtk_spin_button_new_with_range(1, 100, 1);
  gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin), S.size);
  gtk_widget_set_tooltip_text(spin, _("Size of brush, eraser, lines and shapes"));
  gtk_widget_set_valign(spin, GTK_ALIGN_CENTER);
  g_signal_connect(spin, "value-changed", G_CALLBACK(size_changed), NULL);
  gtk_box_append(GTK_BOX(bar), spin);

  S.mode_dd = gtk_drop_down_new_from_strings((const char *const[]){_("Outline"), _("Outline + fill"),
                                                                    _("Fill only"), NULL});
  gtk_widget_set_tooltip_text(S.mode_dd, _("Shapes: outline in color 1, fill in color 2"));
  gtk_widget_set_valign(S.mode_dd, GTK_ALIGN_CENTER);
  g_signal_connect(S.mode_dd, "notify::selected", G_CALLBACK(mode_changed), NULL);
  gtk_box_append(GTK_BOX(bar), S.mode_dd);

  GtkFontDialog *fd = gtk_font_dialog_new();
  S.font_btn = gtk_font_dialog_button_new(fd);
  PangoFontDescription *desc = pango_font_description_from_string("Sans 18");
  gtk_font_dialog_button_set_font_desc(GTK_FONT_DIALOG_BUTTON(S.font_btn), desc);
  pango_font_description_free(desc);
  gtk_font_dialog_button_set_use_font(GTK_FONT_DIALOG_BUTTON(S.font_btn), TRUE);
  gtk_widget_set_valign(S.font_btn, GTK_ALIGN_CENTER);
  gtk_box_append(GTK_BOX(bar), S.font_btn);

  GtkWidget *cols = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
  for (int i = 0; i < 2; i++) {
    GtkWidget *b = gtk_button_new();
    S.swatch[i] = drawn(28, 28, swatch_draw, &S.col[i]);
    gtk_button_set_child(GTK_BUTTON(b), S.swatch[i]);
    gtk_widget_add_css_class(b, "qp-pal");
    gtk_widget_set_focus_on_click(b, FALSE);
    gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text(b, i ? _("Color 2 (right click, eraser, background) - click to change")
                                     : _("Color 1 (left click) - click to change"));
    g_signal_connect(b, "clicked", G_CALLBACK(edit_color), GINT_TO_POINTER(i));
    gtk_box_append(GTK_BOX(cols), b);
  }
  gtk_box_append(GTK_BOX(bar), cols);

  GtkWidget *pal = gtk_grid_new();
  gtk_grid_set_row_spacing(GTK_GRID(pal), 2);
  gtk_grid_set_column_spacing(GTK_GRID(pal), 2);
  gtk_widget_set_valign(pal, GTK_ALIGN_CENTER);
  for (int i = 0; i < 20; i++) {
    GtkWidget *a = drawn(18, 18, swatch_draw, &pal_rgba[i]);
    GtkGesture *g = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(g), 0);
    g_signal_connect(g, "pressed", G_CALLBACK(pal_pressed), &pal_rgba[i]);
    gtk_widget_add_controller(a, GTK_EVENT_CONTROLLER(g));
    gtk_grid_attach(GTK_GRID(pal), a, i % 10, i / 10, 1, 1);
  }
  gtk_box_append(GTK_BOX(bar), pal);

  GtkWidget *barsc = gtk_scrolled_window_new();
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(barsc), GTK_POLICY_EXTERNAL, GTK_POLICY_NEVER);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(barsc), bar);

  /* canvas */
  S.canvas = g_object_new(QP_TYPE_CANVAS, NULL);
  gtk_widget_set_halign(S.canvas, GTK_ALIGN_START);
  gtk_widget_set_valign(S.canvas, GTK_ALIGN_START);
  gtk_widget_set_margin_start(S.canvas, MARGIN); gtk_widget_set_margin_top(S.canvas, MARGIN);
  gtk_widget_set_margin_end(S.canvas, MARGIN); gtk_widget_set_margin_bottom(S.canvas, MARGIN);
  GtkGesture *drag = gtk_gesture_drag_new();
  gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(drag), 0);
  g_signal_connect(drag, "drag-begin", G_CALLBACK(drag_begin), NULL);
  g_signal_connect(drag, "drag-update", G_CALLBACK(drag_update), NULL);
  g_signal_connect(drag, "drag-end", G_CALLBACK(drag_end), NULL);
  gtk_widget_add_controller(S.canvas, GTK_EVENT_CONTROLLER(drag));
  GtkEventController *mo = gtk_event_controller_motion_new();
  g_signal_connect(mo, "motion", G_CALLBACK(motion), NULL);
  g_signal_connect(mo, "leave", G_CALLBACK(leave), NULL);
  gtk_widget_add_controller(S.canvas, mo);

  S.scroll = gtk_scrolled_window_new();
  gtk_widget_set_vexpand(S.scroll, TRUE);
  gtk_widget_add_css_class(S.scroll, "qp-bg");
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(S.scroll), S.canvas);
  GtkEventController *sc = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
  gtk_event_controller_set_propagation_phase(sc, GTK_PHASE_CAPTURE);
  g_signal_connect(sc, "scroll", G_CALLBACK(scroll_cb), NULL);
  gtk_widget_add_controller(S.scroll, sc);
  GtkDropTarget *dt = gtk_drop_target_new(GDK_TYPE_FILE_LIST, GDK_ACTION_COPY);
  g_signal_connect(dt, "drop", G_CALLBACK(on_drop), NULL);
  gtk_widget_add_controller(S.scroll, GTK_EVENT_CONTROLLER(dt));

  S.text_pop = gtk_popover_new();
  S.text_entry = gtk_entry_new();
  gtk_entry_set_placeholder_text(GTK_ENTRY(S.text_entry), _("Type and press Enter"));
  gtk_widget_set_size_request(S.text_entry, 260, -1);
  g_signal_connect(S.text_entry, "activate", G_CALLBACK(text_activate), NULL);
  gtk_popover_set_child(GTK_POPOVER(S.text_pop), S.text_entry);
  gtk_widget_set_parent(S.text_pop, S.canvas);

  S.status = gtk_label_new(NULL);
  gtk_label_set_xalign(GTK_LABEL(S.status), 0);
  gtk_widget_add_css_class(S.status, "qp-status");
  gtk_widget_add_css_class(S.status, "dim-label");

  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_box_append(GTK_BOX(box), barsc);
  gtk_box_append(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
  gtk_box_append(GTK_BOX(box), S.scroll);
  gtk_box_append(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
  gtk_box_append(GTK_BOX(box), S.status);
  gtk_window_set_child(GTK_WINDOW(S.win), box);

  GtkEventController *kc = gtk_event_controller_key_new();
  g_signal_connect(kc, "key-pressed", G_CALLBACK(key_pressed), NULL);
  gtk_widget_add_controller(S.win, kc);

  set_tool(T_PENCIL);
  new_image();
}

static void activate(GApplication *app, gpointer _) {
  if (!S.win) build_ui();
  gtk_window_present(GTK_WINDOW(S.win));
}

static void app_open(GApplication *app, GFile **files, int n, const char *hint, gpointer _) {
  if (!S.win) build_ui();
  load_file(files[0]);
  gtk_window_present(GTK_WINDOW(S.win));
}

int main(int argc, char **argv) {
  setlocale(LC_ALL, "");
  bindtextdomain(GETTEXT_PACKAGE, LOCALEDIR);
  bind_textdomain_codeset(GETTEXT_PACKAGE, "UTF-8");
  textdomain(GETTEXT_PACKAGE);
  /* Software renderer: the window is ready in ~80 ms instead of ~280 (starting Vulkan/GL on NVIDIA costs
   * ~200 ms), and a 2D canvas redrawn only where it changes does not need the GPU. GSK_RENDERER=vulkan to override. */
  const char *backend = g_getenv("GDK_BACKEND");
  if (!backend || !strstr(backend, "broadway")) /* Broadway needs its own renderer */
    g_setenv("GSK_RENDERER", "cairo", FALSE);
  S.app = gtk_application_new(APP_ID, G_APPLICATION_NON_UNIQUE | G_APPLICATION_HANDLES_OPEN);
  g_signal_connect(S.app, "activate", G_CALLBACK(activate), NULL);
  g_signal_connect(S.app, "open", G_CALLBACK(app_open), NULL);
  int r = g_application_run(G_APPLICATION(S.app), argc, argv);
  g_object_unref(S.app);
  return r;
}
