/* Where a phone's picture sits on the panel, for drawing it and for touch.
 * A picture that fits is centred at its own size, which costs the least CPU
 * time.  Any other size is stretched over the whole panel. */
#ifndef OPENENTUNE_PICTURE_LAYOUT_H
#define OPENENTUNE_PICTURE_LAYOUT_H

enum { OPENENTUNE_PANEL_WIDTH = 800, OPENENTUNE_PANEL_HEIGHT = 480 };

struct openentune_picture {
  int x, y, w, h; /* on the panel */
};

static inline struct openentune_picture openentune_place_picture(
    int panel_w, int panel_h, int pic_w, int pic_h) {
  struct openentune_picture p = {0, 0, panel_w, panel_h};
  if (pic_w > 0 && pic_h > 0 && pic_w <= panel_w && pic_h <= panel_h) {
    p.x = ((panel_w - pic_w) / 2) & ~7; /* keeps rows aligned for NEON */
    p.y = (panel_h - pic_h) / 2;
    p.w = pic_w;
    p.h = pic_h;
  }
  return p;
}

/* Turns a panel position into one of range_w x range_h over the picture,
 * limited to the picture.  Returns 0 if the position is beside it. */
static inline int openentune_touch_picture(const struct openentune_picture *p,
                                           int range_w, int range_h, int *x,
                                           int *y) {
  int px = *x - p->x, py = *y - p->y;
  const int inside = px >= 0 && py >= 0 && px < p->w && py < p->h;
  if (px < 0) px = 0;
  if (py < 0) py = 0;
  if (px > p->w - 1) px = p->w - 1;
  if (py > p->h - 1) py = p->h - 1;
  *x = px * range_w / p->w;
  *y = py * range_h / p->h;
  return inside;
}

#endif
