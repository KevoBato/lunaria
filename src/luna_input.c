/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "luna_boot.h"
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <pthread.h>
#include <stdatomic.h>
#include <errno.h>
#include <time.h>
int luna_event_count(const luna_touch_event *e)
{
  return e ? (e->pointer_count ? e->pointer_count : 1) : 0;
}
int luna_event_id(const luna_touch_event *e, int i)
{
  return i >= 0 && i < luna_event_count(e) ? (e->pointer_count ? e->pointers[i].id : 0) : -1;
}
float luna_event_x(const luna_touch_event *e, int i)
{
  return i >= 0 && i < luna_event_count(e) ? (e->pointer_count ? e->pointers[i].x : e->x) : 0;
}
float luna_event_y(const luna_touch_event *e, int i)
{
  return i >= 0 && i < luna_event_count(e) ? (e->pointer_count ? e->pointers[i].y : e->y) : 0;
}

float luna_event_axis(const luna_touch_event *e,int axis,int index)
{
  if (index<0 || index>=luna_event_count(e)) return 0;
  if (e->source==LUNA_SOURCE_JOYSTICK) {
    const int slot=luna_pad_axis_slot(axis);
    return slot>=0 ? e->pad[slot] : 0.f;
  }
  if (axis==0) return luna_event_x(e,index);
  if (axis==1) return luna_event_y(e,index);
  if (axis==2) {
    int action=e->action&255;
    return action==1 || action==3 || (action==6 && index==((e->action>>8)&255)) ? 0.f : 1.f;
  }
  /* This virtual touchscreen has no size/tilt/distance sensors. */
  return 0.f;
}

int luna_touch_update(luna_touch_state *s, int id, int action, float x, float y,
                      long long now, luna_touch_event *out)
{
  int index = -1;
  if (!s || !out || id < 0 || id > 31 || action < 0 || action > 3) return 0;
  for (int i = 0; i < s->count; ++i) if (s->points[i].id == id) index = i;
  if (action == 3) {
    if (!s->count) return 0;
  } else if (action == 0) {
    if (index >= 0 || s->count >= LUNA_TOUCH_MAX) return 0;
    if (!s->count) s->down_ms = now;
    index = s->count++;
    s->points[index].id = id;
  } else if (index < 0) return 0;
  if (action != 3) {
    s->points[index].x = x;
    s->points[index].y = y;
  }
  memset(out, 0, sizeof *out);
  out->action = action;
  if (s->count > 1 && (action == 0 || action == 1))
    out->action = (action == 0 ? 5 : 6) | (index << 8);
  out->pointer_count = s->count;
  memcpy(out->pointers, s->points, (size_t)s->count * sizeof s->points[0]);
  out->x = s->points[0].x;
  out->y = s->points[0].y;
  out->event_ms = now;
  out->down_ms = s->down_ms;
  if (action == 1) {
    --s->count;
    memmove(&s->points[index], &s->points[index + 1],
            (size_t)(s->count - index) * sizeof s->points[0]);
  } else if (action == 3) s->count = 0;
  return 1;
}

/* GLFW's stable public key values; the mapper has no GLFW dependency. */
static int key_code(const char *s)
{
  if (!strcmp(s, "SPACE")) return 32;
  if (!strcmp(s, "SHIFT")) return 340;
  if (!strcmp(s, "CTRL")) return 341;
  /* Mouse inputs have no GLFW key value; these are the mapper's own (above GLFW_KEY_LAST). */
  if (!strcmp(s, "MOUSE3")) return LUNA_KEY_MOUSE3;
  if (!strcmp(s, "WHEELUP")) return LUNA_KEY_WHEELUP;
  if (!strcmp(s, "WHEELDOWN")) return LUNA_KEY_WHEELDOWN;
  static const char *const pad[LUNA_PAD_BUTTONS] = {
    "PAD_A", "PAD_B", "PAD_X", "PAD_Y", "PAD_LB", "PAD_RB", "PAD_BACK", "PAD_START",
    "PAD_GUIDE", "PAD_L3", "PAD_R3", "PAD_UP", "PAD_RIGHT", "PAD_DOWN", "PAD_LEFT",
    "PAD_LT", "PAD_RT"
  };
  for (int i = 0; i < LUNA_PAD_BUTTONS; ++i) if (!strcmp(s, pad[i])) return LUNA_PAD_KEY(i);
  if (!strcmp(s, "PAD_SELECT")) return LUNA_PAD_KEY(6);
  if (s[0] && !s[1] && ((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= '0' && s[0] <= '9'))) return s[0];
  return -1;
}
static int unit(float v) {
  return isfinite(v) && v >= 0 && v <= 1;
}

/* Tokens of one keymap line, split on blanks (the line is modified). */
static int split(char *line, char **tok, int max)
{
  int n = 0;
  for (char *p = strtok(line, " \t\r\n"); p && n < max; p = strtok(NULL, " \t\r\n")) tok[n++] = p;
  return n;
}
static int number(const char *s, float *v)
{
  char *end;
  *v = strtof(s, &end);
  return end != s && !*end && isfinite(*v);
}
static int whole(const char *s, int lo, int hi, int *v)
{
  char *end;
  long n = strtol(s, &end, 10);
  if (end == s || *end || n < lo || n > hi) return 0;
  *v = (int)n;
  return 1;
}
/* Ids: 0 is the mouse, 1 the stick, then one per contact a key can press. */
static int claim_ids(luna_keymap *m, int n)
{
  int next = 2;
  for (int i = 0; i < m->count; ++i) next += m->buttons[i].npoints;
  for (int i = 0; i < m->nmacros; ++i) next += LUNA_KEY_POINTS;
  return next + n <= LUNA_LOOK_ID ? next : -1;
}
static int key_taken(const luna_keymap *m, int code)
{
  if (code == 'W' || code == 'A' || code == 'S' || code == 'D') return 1;
  for (int i = 0; i < m->count; ++i) if (m->buttons[i].key == code) return 1;
  for (int i = 0; i < m->nmacros; ++i) if (m->macros[i].key == code) return 1;
  return 0;
}
static int parse_button(luna_keymap *m, char *line)
{
  char *t[16];
  int n = split(line, t, 16), code, np = 0, repeat = 0, hold = 0;
  float v[2 * LUNA_KEY_POINTS];
  if (n < 4 || (code = key_code(t[1])) < 0 || key_taken(m, code)) return 0;
  for (int i = 2; i < n; ++i) {
    if (!strncmp(t[i], "repeat=", 7)) {
      if (!whole(t[i] + 7, 10, 60000, &repeat)) return 0;
    }
    else if (!strncmp(t[i], "hold=", 5)) {
      if (!whole(t[i] + 5, 1, 60000, &hold)) return 0;
    }
    else {
      if (np >= 2 * LUNA_KEY_POINTS || !number(t[i], &v[np]) || !unit(v[np])) return 0;
      ++np;
    }
  }
  if (np < 2 || (np & 1)) return 0;
  if (!hold) hold = repeat && repeat / 2 < 30 ? repeat / 2 : 30;
  if (repeat && hold >= repeat) return 0;
  int id = claim_ids(m, np / 2);
  if (id < 0) return 0;
  luna_key_binding *b = &m->buttons[m->count++];
  memset(b, 0, sizeof *b);
  b->key = code;
  b->npoints = np / 2;
  b->id = id;
  b->repeat_ms = repeat;
  b->hold_ms = hold;
  for (int i = 0; i < b->npoints; ++i) {
    b->px[i] = v[2 * i];
    b->py[i] = v[2 * i + 1];
  }
  b->x = b->px[0];
  b->y = b->py[0];
  return 1;
}
static int parse_macro(luna_keymap *m, char *line)
{
  char *t[2 + LUNA_MACRO_STEPS + 1];
  int n = split(line, t, 2 + LUNA_MACRO_STEPS + 1), code;
  if (n < 3 || (code = key_code(t[1])) < 0 || key_taken(m, code)) return 0;
  int id = claim_ids(m, LUNA_KEY_POINTS);
  if (id < 0) return 0;
  luna_macro *mc = &m->macros[m->nmacros];
  memset(mc, 0, sizeof *mc);
  mc->key = code;
  mc->id = id;
  for (int i = 2; i < n; ++i) {
    if (!strcmp(t[i], "loop")) {
      mc->loop = 1;
      continue;
    }
    if (mc->nsteps == LUNA_MACRO_STEPS) return 0;
    luna_macro_step *st = &mc->steps[mc->nsteps++];
    if (t[i][0] == '@') {
      if (!whole(t[i] + 1, 1, 600000, &st->wait_ms)) return 0;
      continue;
    }
    st->hold_ms = 30;
    char *slash = strchr(t[i], '/');
    if (slash) {
      *slash = 0;
      if (!whole(slash + 1, 1, 60000, &st->hold_ms)) return 0;
    }
    for (char *pt = strtok(t[i], "|"); pt; pt = strtok(NULL, "|")) {
      char *comma = strchr(pt, ',');
      if (!comma || st->npoints == LUNA_KEY_POINTS) return 0;
      *comma = 0;
      if (!number(pt, &st->x[st->npoints]) || !number(comma + 1, &st->y[st->npoints]) ||
          !unit(st->x[st->npoints]) || !unit(st->y[st->npoints])) return 0;
      ++st->npoints;
    }
    if (!st->npoints) return 0;
  }
  ++m->nmacros;
  return 1;
}
int luna_keymap_load(luna_keymap *m, const char *path)
{
  luna_keymap next = {0};
  if (!path || !*path || !strcmp(path, "off")) {
    *m = next;
    return 1;
  }
  FILE *f = fopen(path, "r");
  if (!f) return 0;
  char line[256], name[32], key[32], extra;
  int ok = 1, stick = 0;
  while (fgets(line, sizeof line, f)) {
    float x, y, radius;
    if (sscanf(line, " %31s", name) != 1 || name[0] == '#') continue;
    if (!strcmp(name, "stick")) {
      if (stick || sscanf(line, " %*s %f %f %f %c", &x, &y, &radius, &extra) != 3 ||
          !unit(x) || !unit(y) || !isfinite(radius) || radius <= 0 || radius > .5f) {
        ok = 0;
        break;
      }
      next.stick_x = x;
      next.stick_y = y;
      next.radius = radius;
      stick = 1;
    } else if (!strcmp(name, "walk")) {
      if (next.walk_key || sscanf(line, " %*s %31s %f %c", key, &radius, &extra) != 2 ||
          key_code(key) < 0 || !isfinite(radius) || radius <= 0 || radius > .5f) {
        ok = 0;
        break;
      }
      next.walk_key = key_code(key);
      next.walk_radius = radius;
      if (next.walk_key == 'W' || next.walk_key == 'A' || next.walk_key == 'S' || next.walk_key == 'D') {
        ok = 0;
        break;
      }
    } else if (!strcmp(name, "look")) {
      float speed;
      if (next.look || sscanf(line, " %*s %f %f %f %c", &x, &y, &speed, &extra) != 3 ||
          !unit(x) || !unit(y) || !isfinite(speed) || speed <= 0 || speed > 20) {
        ok = 0;
        break;
      }
      next.look = 1;
      next.look_x = x;
      next.look_y = y;
      next.look_speed = speed;
    } else if (!strcmp(name, "button")) {
      if (next.count == LUNA_KEYMAP_BUTTONS || !parse_button(&next, line)) {
        ok = 0;
        break;
      }
    } else if (!strcmp(name, "macro")) {
      if (next.nmacros == LUNA_KEYMAP_MACROS || !parse_macro(&next, line)) {
        ok = 0;
        break;
      }
    } else {
      ok = 0;
      break;
    }
  }
  if (ferror(f)) ok = 0;
  fclose(f);
  if (!ok || !stick) return 0;
  if (next.walk_key) {
    if (next.walk_radius >= next.radius) return 0;
    for (int i = 0; i < next.count; ++i)
      if (next.buttons[i].key == next.walk_key) return 0;
  }
  next.enabled = 1;
  *m = next;
  return 1;
}

static long long (*clock_fn)(void);
static long long clock_ms(void)
{
  if (clock_fn) return clock_fn();
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
void luna_input_set_clock(long long (*now_ms)(void)) {
  clock_fn = now_ms;
}

/* pending counts contacts, so a cursor with work left always reaches a tap. */
static void macro_skip_waits(luna_macro_cursor *c, const luna_macro *mc)
{
  while (!mc->steps[c->step].npoints)
    c->at_ms += mc->steps[c->step++].wait_ms;
}

static void macro_start(luna_keymap *m, int index, long long now)
{
  luna_macro *mc = &m->macros[index];
  int need = 0;
  for (int i = 0; i < mc->nsteps; ++i) need += 2 * mc->steps[i].npoints;
  if (!need || m->nqueue + need > LUNA_TIMED_MAX) return;
  mc->pending = need;
  m->nqueue += need;
  luna_macro_cursor *c = &m->active[m->active_count++];
  *c = (luna_macro_cursor){ .at_ms = now, .macro = index };
  macro_skip_waits(c, mc);
}

static void macro_tick(luna_keymap *m, long long now, float w, float h, luna_keymap_emit emit, void *ctx)
{
  while (m->active_count) {
    int best = 0;
    for (int i = 1; i < m->active_count; ++i)
      if (m->active[i].at_ms < m->active[best].at_ms) best = i;
    luna_macro_cursor *c = &m->active[best];
    if (c->at_ms > now) break;
    luna_macro *mc = &m->macros[c->macro];
    const luna_macro_step *st = &mc->steps[c->step];
    /* Press in declaration order, release in reverse. */
    int up = c->offset >= st->npoints;
    int p = up ? 2 * st->npoints - 1 - c->offset : c->offset;
    if (up) mc->down &= ~(1u << p);
    else mc->down |= 1u << p;
    --m->nqueue;
    if (!--mc->pending) {
      --m->active_count;
      memmove(c, c + 1, (m->active_count - best) * sizeof *c);
    } else if (++c->offset == st->npoints) {
      c->at_ms += st->hold_ms;
    } else if (c->offset == 2 * st->npoints) {
      c->offset = 0;
      ++c->step;
      macro_skip_waits(c, mc);
    }
    emit(ctx, mc->id + p, up, st->x[p] * w, st->y[p] * h);
  }
}
static void stick_event(luna_keymap *m, float w, float h, luna_keymap_emit emit, void *ctx)
{
  /* direction[] holds one bit per source (1 keyboard, 2 d-pad). */
  float dx = (float)(!!m->direction[3] - !!m->direction[1]);
  float dy = (float)(!!m->direction[2] - !!m->direction[0]);
  int held = 0, analog = m->pad_x != 0 || m->pad_y != 0;
  for (int i = 0; i < 4; ++i) held |= m->direction[i];
  held |= analog;
  float x = m->stick_x * w, y = m->stick_y * h;
  if (!held) {
    if (m->stick_down) emit(ctx, 1, 1, x, y);
    m->stick_down = 0;
    return;
  }
  if (!m->stick_down) {
    emit(ctx, 1, 0, x, y);
    m->stick_down = 1;
  }
  float length = sqrtf(dx * dx + dy * dy);
  if (analog) {
    /* The stick's own deflection says how far: no walk key needed. */
    float r = m->radius * fminf(w, h);
    x += m->pad_x * r;
    y += m->pad_y * r;
  } else if (length > 0) {
    float r = (m->walk_held ? m->walk_radius : m->radius) * fminf(w, h);
    x += dx * r / length;
    y += dy * r / length;
  }
  emit(ctx, 1, 2, x, y);
}
int luna_keymap_key(luna_keymap *m, int key, int pressed, float w, float h, luna_keymap_emit emit, void *ctx)
{
  if (!m->enabled || w <= 0 || h <= 0) return 0;
  int shift_bit = key == 344 ? 2 : 1;
  if (key == 344) key = 340;
  int ctrl_bit = key == 345 ? 2 : 1;
  if (key == 345) key = 341;
  if (m->walk_key && key == m->walk_key) {
    int bit = key == 340 ? shift_bit : ctrl_bit;
    int held = key == 340 || key == 341 ? (pressed ? m->walk_held | bit : m->walk_held & ~bit) : !!pressed;
    if (!!held != !!m->walk_held) {
      m->walk_held = held;
      stick_event(m, w, h, emit, ctx);
    }
    else m->walk_held = held;
    return 1;
  }
  const char *wasd = "WASD";
  for (int i = 0; i < 4; ++i) if (key == wasd[i]) {
      int d = pressed ? m->direction[i] | 1 : m->direction[i] & ~1;
      if (!!d != !!m->direction[i]) {
        m->direction[i] = d;
        stick_event(m, w, h, emit, ctx);
      }
      m->direction[i] = d;
      return 1;
    }
  for (int i = 0; i < m->count; ++i) if (key == m->buttons[i].key) {
      luna_key_binding *b = &m->buttons[i];
      int bit = key == 340 ? shift_bit : ctrl_bit;
      int held = key == 340 || key == 341 ? (pressed ? b->held | bit : b->held & ~bit) : !!pressed;
      if (!!held != !!b->held) {
        if (held) {
          b->cycle_ms = clock_ms();
          for (int p = 0; p < b->npoints; ++p) emit(ctx, b->id + p, 0, b->px[p] * w, b->py[p] * h);
          b->phase = 1;
        } else if (b->phase) {
          for (int p = b->npoints - 1; p >= 0; --p) emit(ctx, b->id + p, 1, b->px[p] * w, b->py[p] * h);
          b->phase = 0;
        }
      }
      b->held = held;
      return 1;
    }
  for (int i = 0; i < m->nmacros; ++i) if (key == m->macros[i].key) {
      luna_macro *mc = &m->macros[i];
      mc->held = !!pressed;
      if (pressed && !mc->pending) macro_start(m, i, clock_ms());
      return 1;
    }
  /* An unbound d-pad moves the joystick like W/A/S/D. */
  static const int dpad[4] = { LUNA_PAD_KEY(11), LUNA_PAD_KEY(14), LUNA_PAD_KEY(13), LUNA_PAD_KEY(12) };
  for (int i = 0; i < 4; ++i) if (key == dpad[i]) {
      int d = pressed ? m->direction[i] | 2 : m->direction[i] & ~2;
      if (!!d != !!m->direction[i]) {
        m->direction[i] = d;
        stick_event(m, w, h, emit, ctx);
      }
      m->direction[i] = d;
      return 1;
    }
  return 0;
}

/* Radial dead zone; the rest of the travel is rescaled to 0..1. */
#define LUNA_STICK_DEAD 0.2f
static void dead_zone(float *x, float *y)
{
  float len = sqrtf(*x * *x + *y * *y);
  if (!isfinite(len) || len < LUNA_STICK_DEAD) {
    *x = *y = 0;
    return;
  }
  float scaled = fminf(1.f, (len - LUNA_STICK_DEAD) / (1.f - LUNA_STICK_DEAD));
  *x *= scaled / len;
  *y *= scaled / len;
}
static void look_up(luna_keymap *m, luna_keymap_emit emit, void *ctx)
{
  if (m->look_down) emit(ctx, LUNA_LOOK_ID, 1, m->look_cx, m->look_cy);
  m->look_down = 0;
}
int luna_keymap_axis(luna_keymap *m, int stick, float x, float y, float w, float h,
                     luna_keymap_emit emit, void *ctx)
{
  if (!m->enabled || w <= 0 || h <= 0) return 0;
  dead_zone(&x, &y);
  if (stick == 0) {
    /* Small wobble is not worth a MotionEvent; crossing zero always is. */
    int was = m->pad_x != 0 || m->pad_y != 0, is = x != 0 || y != 0;
    if (was == is && fabsf(x - m->pad_x) < .01f && fabsf(y - m->pad_y) < .01f) return 1;
    m->pad_x = x;
    m->pad_y = y;
    stick_event(m, w, h, emit, ctx);
    return 1;
  }
  if (stick != 1 || !m->look) return 0;
  m->look_ax = x;
  m->look_ay = y;
  if (x == 0 && y == 0) look_up(m, emit, ctx);
  return 1;
}
/* The right stick holds a finger down at the look anchor and slides it at
 * look_speed screen-heights per second; before it runs out of room the
 * finger lifts and lands at the anchor again, as a player's thumb would. */
static void look_tick(luna_keymap *m, long long now, float w, float h, luna_keymap_emit emit, void *ctx)
{
  if (!m->look || (m->look_ax == 0 && m->look_ay == 0)) return;
  float side = fminf(w, h), ax = m->look_x * w, ay = m->look_y * h;
  if (!m->look_down) {
    m->look_cx = ax;
    m->look_cy = ay;
    m->look_down = 1;
    m->look_ms = now;
    emit(ctx, LUNA_LOOK_ID, 0, ax, ay);
    return;
  }
  long long dt = now - m->look_ms;
  m->look_ms = now;
  if (dt <= 0) return;
  if (dt > 50) dt = 50;   /* a stalled frame should not fling the camera */
  float step = m->look_speed * side * (float)dt / 1000.f;
  m->look_cx = fminf(fmaxf(m->look_cx + m->look_ax * step, 0), w - 1);
  m->look_cy = fminf(fmaxf(m->look_cy + m->look_ay * step, 0), h - 1);
  emit(ctx, LUNA_LOOK_ID, 2, m->look_cx, m->look_cy);
  float dx = m->look_cx - ax, dy = m->look_cy - ay;
  if (sqrtf(dx * dx + dy * dy) > .25f * side) look_up(m, emit, ctx);
}
void luna_keymap_release(luna_keymap *m, float w, float h, luna_keymap_emit emit, void *ctx)
{
  memset(m->direction, 0, sizeof m->direction);
  m->walk_held = 0;
  m->pad_x = m->pad_y = 0;
  stick_event(m, w, h, emit, ctx);
  look_up(m, emit, ctx);
  m->look_ax = m->look_ay = 0;
  for (int i = 0; i < m->count; ++i) {
    luna_key_binding *b = &m->buttons[i];
    if (b->held && b->phase)
      for (int p = b->npoints - 1; p >= 0; --p) emit(ctx, b->id + p, 1, b->px[p] * w, b->py[p] * h);
    b->held = b->phase = 0;
  }
  for (int i = 0; i < m->nmacros; ++i) {
    luna_macro *mc = &m->macros[i];
    for (int p = 0; p < LUNA_KEY_POINTS; ++p)
      if (mc->down & (1u << p)) emit(ctx, mc->id + p, 1, 0, 0);
    mc->down = 0;
    mc->held = 0;
    mc->pending = 0;
  }
  m->active_count = m->nqueue = 0;
}


/* ---- recording and replay ------------------------------------------------ */
static pthread_mutex_t rec_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *rec_file;
static atomic_bool recording;
static long long rec_start_ms;
static char rec_last[4096];
static __thread int replaying;   /* replayed contacts are not recorded again */
struct play_touch {
  float x, y;
  unsigned char id, action;
};
/* Keep millisecond timestamps at full precision without tail padding
 * on 64-bit hosts. Only the touch payload leaves the replay lock. */
#pragma pack(push, 4)
struct play_event {
  long long ms;
  struct play_touch touch;
};
#pragma pack(pop)
static struct play_event *play_events;
/* Monotonic times and file offsets are nonnegative signed 64-bit values.
 * Their unsigned sum leaves UINT64_MAX available for inactive replay. */
static _Atomic uint64_t play_due = UINT64_MAX;
static int play_count;
static int play_next, play_loop, play_stop;
static long long play_start_ms;
static unsigned play_down;       /* ids 0..31 currently pressed by the replay */

int luna_record_start(const char *path)
{
  if (!path || !*path) return 0;
  pthread_mutex_lock(&rec_lock);
  if (rec_file) fclose(rec_file);
  rec_file = fopen(path, "w");
  if (rec_file) {
    fputs("# lunaria-input 1: ms id action(0 down,1 up,2 move,3 cancel) x y (fractions of the view)\n", rec_file);
    rec_start_ms = clock_ms();
    snprintf(rec_last, sizeof rec_last, "%s", path);
  }
  int ok = rec_file != NULL;
  atomic_store(&recording, ok);
  pthread_mutex_unlock(&rec_lock);
  return ok;
}
void luna_record_stop(void)
{
  pthread_mutex_lock(&rec_lock);
  if (rec_file) {
    fclose(rec_file);
    rec_file = NULL;
    atomic_store(&recording, false);
  }
  pthread_mutex_unlock(&rec_lock);
}
int luna_record_active(void)
{
  return atomic_load_explicit(&recording, memory_order_relaxed);
}
void luna_record_event(int id, int action, float nx, float ny)
{
  if (replaying || !luna_record_active()) return;
  pthread_mutex_lock(&rec_lock);
  if (rec_file)
    fprintf(rec_file, "%lld %d %d %.6f %.6f\n", clock_ms() - rec_start_ms, id, action, nx, ny);
  pthread_mutex_unlock(&rec_lock);
}
void luna_record_last_path(char *out, size_t cap)
{
  if (!out || !cap) return;
  pthread_mutex_lock(&rec_lock);
  snprintf(out, cap, "%s", rec_last);
  pthread_mutex_unlock(&rec_lock);
}
/* Parse the five recording fields without narrowing untrusted integers. */
static int parse_play_event(const char *line, struct play_event *event)
{
  char *end;
  errno = 0;
  long long ms = strtoll(line, &end, 10);
  if (end == line || errno == ERANGE) return 0;
  const char *p = end;
  long id = strtol(p, &end, 10);
  if (end == p || id < 0 || id > 31) return 0;
  p = end;
  long action = strtol(p, &end, 10);
  if (end == p || action < 0 || action > 3) return 0;
  p = end;
  float x = strtof(p, &end);
  if (end == p || !isfinite(x)) return 0;
  p = end;
  float y = strtof(p, &end);
  if (end == p || !isfinite(y)) return 0;
  *event = (struct play_event){ms, {x, y, (unsigned char)id, (unsigned char)action}};
  return 1;
}

int luna_play_start(const char *path, int loop)
{
  enum { MAX_EVENTS = 200000 };
  FILE *f = path && *path ? fopen(path, "r") : NULL;
  if (!f) return 0;
  struct play_event *ev = NULL;
  int n = 0, cap = 0;
  char line[256];
  long long last = 0;
  while (fgets(line, sizeof line, f)) {
    struct play_event e;
    if (line[0] == '#' || line[0] == '\n') continue;
    if (n == MAX_EVENTS || !parse_play_event(line, &e) || e.ms < last) goto fail;
    if (n == cap) {
      cap = cap ? cap * 2 : 16;
      if (cap > MAX_EVENTS) cap = MAX_EVENTS;
      struct play_event *grown = realloc(ev, (size_t)cap * sizeof *ev);
      if (!grown) goto fail;
      ev = grown;
    }
    last = e.ms;
    ev[n++] = e;
  }
  if (ferror(f) || !n) goto fail;
  fclose(f);
  if (n < cap) {
    struct play_event *trimmed = realloc(ev, (size_t)n * sizeof *ev);
    if (trimmed) ev = trimmed;
  }
  pthread_mutex_lock(&rec_lock);
  struct play_event *old = play_events;
  play_events = ev;
  play_next = 0;
  play_loop = !!loop;
  play_stop = 0;
  play_start_ms = clock_ms();
  play_count = n;
  atomic_store(&play_due, (uint64_t)play_start_ms + ev[0].ms);
  snprintf(rec_last, sizeof rec_last, "%s", path);
  pthread_mutex_unlock(&rec_lock);
  free(old);
  return 1;
fail:
  fclose(f);
  free(ev);
  return 0;
}
void luna_play_stop(void)
{
  pthread_mutex_lock(&rec_lock);
  if (play_events) {
    play_stop = 1;
    atomic_store(&play_due, 0); /* Release held contacts on the next tick. */
  }
  pthread_mutex_unlock(&rec_lock);
}
int luna_play_active(void)
{
  return atomic_load_explicit(&play_due, memory_order_relaxed) != UINT64_MAX;
}
static void play_tick(long long now, float w, float h, luna_keymap_emit emit, void *ctx)
{
  enum { BATCH = 64 };
  struct play_touch due[BATCH];
  int n = 0;
  pthread_mutex_lock(&rec_lock);
  int count = play_count;
  if (!play_events) {
    pthread_mutex_unlock(&rec_lock);
    return;
  }
  if (!play_stop) {
    long long elapsed = now - play_start_ms;
    const struct play_event *events = play_events + play_next;
    int limit = count - play_next;
    if (limit > BATCH) limit = BATCH;
    for (; n < limit && events[n].ms <= elapsed; ++n)
      due[n] = events[n].touch;
    play_next += n;
  }
  struct play_event *finished = NULL;
  bool release = play_stop || play_next == count;
  if (release && play_loop && !play_stop) {
    play_next = 0;
    play_start_ms = now;
  } else if (release) {
    finished = play_events;
    play_events = NULL;
  }
  atomic_store(&play_due, play_events ? (uint64_t)play_start_ms + play_events[play_next].ms : UINT64_MAX);
  pthread_mutex_unlock(&rec_lock);
  free(finished);
  if (!n && !release) return;
  replaying = 1;
  for (int i = 0; i < n; ++i) {
    if (due[i].action == 0) play_down |= 1u << due[i].id;
    else if (due[i].action == 1) play_down &= ~(1u << due[i].id);
    else if (due[i].action == 3) play_down = 0;
    emit(ctx, due[i].id, due[i].action, due[i].x * w, due[i].y * h);
  }
  if (release) {
    for (int id = 0; id < 32; ++id) if (play_down & (1u << id)) emit(ctx, id, 1, 0, 0);
    play_down = 0;
  }
  replaying = 0;
}

void luna_input_tick(luna_keymap *m, float w, float h, luna_keymap_emit emit, void *ctx)
{
  bool mapped = m && m->enabled && w > 0 && h > 0;
  uint64_t due = atomic_load_explicit(&play_due, memory_order_relaxed);
  if (!mapped && due == UINT64_MAX) return;
  long long now = clock_ms();
  if (mapped) {
    for (int i = 0; i < m->count; ++i) {
      luna_key_binding *b = &m->buttons[i];
      if (!b->repeat_ms || !b->held) continue;
      if (b->phase && now - b->cycle_ms >= b->hold_ms) {
        for (int p = b->npoints - 1; p >= 0; --p) emit(ctx, b->id + p, 1, b->px[p] * w, b->py[p] * h);
        b->phase = 0;
      }
      if (!b->phase && now - b->cycle_ms >= b->repeat_ms) {
        /* A stalled tick resumes from now rather than bursting. */
        b->cycle_ms = now - b->cycle_ms >= 2 * b->repeat_ms ? now : b->cycle_ms + b->repeat_ms;
        for (int p = 0; p < b->npoints; ++p) emit(ctx, b->id + p, 0, b->px[p] * w, b->py[p] * h);
        b->phase = 1;
      }
    }
    macro_tick(m, now, w, h, emit, ctx);
    for (int i = 0; i < m->nmacros; ++i)
      if (m->macros[i].loop && m->macros[i].held && !m->macros[i].pending) macro_start(m, i, now);
    look_tick(m, now, w, h, emit, ctx);
  }
  if ((uint64_t)now >= due) play_tick(now, w, h, emit, ctx);
}

/* One process-wide selection, shared by the overlay and the input producer. */
static pthread_mutex_t selection_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t selection_once = PTHREAD_ONCE_INIT;
static _Atomic(luna_keymap *) selection;
static char selection_path[4096];
static void selection_init(void)
{
  const char *path = getenv("LUNARIA_KEYMAP");
  if (!path || !*path) path = "off";
  luna_keymap *initial = calloc(1, sizeof *initial);
  if (!initial || strlen(path) >= sizeof selection_path || !luna_keymap_load(initial, path)) {
    fprintf(stderr, "[input] invalid keymap: %s\n", path);
    path = "off";
  }
  strcpy(selection_path, path);
  atomic_store(&selection, initial);
}
int luna_keymap_select(const char *path)
{
  if (!path || !*path) path = "off";
  if (strlen(path) >= sizeof selection_path) return 0;
  luna_keymap *next = malloc(sizeof *next);
  if (!next || !luna_keymap_load(next, path)) {
    free(next);
    return 0;
  }
  pthread_once(&selection_once, selection_init);
  pthread_mutex_lock(&selection_lock);
  strcpy(selection_path, path);
  luna_keymap *old = atomic_exchange(&selection, next);
  pthread_mutex_unlock(&selection_lock);
  free(old);
  return 1;
}
void luna_keymap_current(char *out, size_t cap)
{
  if (!out || !cap) return;
  pthread_once(&selection_once, selection_init);
  pthread_mutex_lock(&selection_lock);
  snprintf(out, cap, "%s", selection_path);
  pthread_mutex_unlock(&selection_lock);
}
int luna_keymap_take(luna_keymap *out)
{
  pthread_once(&selection_once, selection_init);
  /* The exchange hands the consumer exclusive ownership of the snapshot. */
  if (!atomic_load_explicit(&selection, memory_order_relaxed)) return 0;
  luna_keymap *next = atomic_exchange(&selection, NULL);
  if (!next) return 0;
  *out = *next;
  free(next);
  return 1;
}


/* ---- the game controller as an Android InputDevice ---------------------- */
/* Slot order of luna_touch_event.pad[]: the axes Android's evdev mapping
 * gives an Xbox-layout controller.  Triggers report on both the trigger and
 * the GAS/BRAKE axes, as Android does, because games read either. */
static const int pad_axes[LUNA_PAD_AXES] = {
  0 /* X */, 1 /* Y */, 11 /* Z */, 14 /* RZ */, 15 /* HAT_X */, 16 /* HAT_Y */,
  17 /* LTRIGGER */, 18 /* RTRIGGER */, 22 /* GAS */, 23 /* BRAKE */
};
int luna_pad_axis_slot(int axis)
{
  for (int i = 0; i < LUNA_PAD_AXES; ++i) if (pad_axes[i] == axis) return i;
  return -1;
}
int luna_pad_axis_at(int slot)
{
  return slot >= 0 && slot < LUNA_PAD_AXES ? pad_axes[slot] : -1;
}
void luna_pad_axis_range(int axis, float *min, float *max, float *flat, float *fuzz)
{
  const int slot = luna_pad_axis_slot(axis);
  const int trigger = slot >= 6, hat = slot == 4 || slot == 5;
  if (min) *min = trigger ? 0.f : -1.f;
  if (max) *max = 1.f;
  /* GLFW has already applied the controller's own calibration; a small flat
   * region is what Android reports for a typical stick. */
  if (flat) *flat = trigger || hat ? 0.f : 0.0157f;
  if (fuzz) *fuzz = 0.f;
}
void luna_pad_motion(luna_touch_event *out, const float axes[LUNA_PAD_AXES], long long now_ms)
{
  memset(out, 0, sizeof *out);
  out->action = 2;   /* ACTION_MOVE */
  out->source = LUNA_SOURCE_JOYSTICK;
  out->device_id = LUNA_PAD_DEVICE_ID;
  memcpy(out->pad, axes, sizeof out->pad);
  out->x = axes[0];
  out->y = axes[1];
  out->event_ms = out->down_ms = now_ms;
  out->pointer_count = 1;
  out->pointers[0] = (luna_touch_point) { 0, axes[0], axes[1] };
}

static pthread_mutex_t pad_lock = PTHREAD_MUTEX_INITIALIZER;
static luna_gamepad_info pad_info;
void luna_gamepad_set(const luna_gamepad_info *info)
{
  pthread_mutex_lock(&pad_lock);
  if (info && info->connected) pad_info = *info;
  else memset(&pad_info, 0, sizeof pad_info);
  pthread_mutex_unlock(&pad_lock);
}
int luna_gamepad_get(luna_gamepad_info *out)
{
  pthread_mutex_lock(&pad_lock);
  const int connected = pad_info.connected;
  if (out) *out = pad_info;
  pthread_mutex_unlock(&pad_lock);
  return connected;
}
/* Only the controller is listed.  The touchscreen and the virtual keyboard
 * still answer InputDevice.getDevice() (events name them), but the list
 * stays what it was before controllers existed, so titles that walk it to
 * decide "is a gamepad attached" see exactly the controller. */
int luna_input_device_ids(int *out, int capacity)
{
  if (!luna_gamepad_get(NULL)) return 0;
  if (out && capacity > 0) out[0] = LUNA_PAD_DEVICE_ID;
  return 1;
}
int luna_input_device_sources(int id)
{
  if (id == LUNA_TOUCH_DEVICE_ID) return LUNA_SOURCE_TOUCHSCREEN;
  if (id == -1) return LUNA_SOURCE_KEYBOARD;  /* KeyCharacterMap.VIRTUAL_KEYBOARD */
  if (id == LUNA_PAD_DEVICE_ID && luna_gamepad_get(NULL))
    return LUNA_SOURCE_GAMEPAD | LUNA_SOURCE_DPAD | LUNA_SOURCE_JOYSTICK;
  return 0;
}

