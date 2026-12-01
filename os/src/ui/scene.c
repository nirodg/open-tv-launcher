/* ui/scene.c — focus engine + navigation + layers.
 * Faithful port of prototype/index.html core: score()/move()/setFocus/
 * restoreFocus/bump, openLayer/closeLayer, go/back/refresh, toast/hud timers.
 * Layout space is 1920×1080; nodes carry rects identical to the drawn visuals. */
#define _GNU_SOURCE
#include "ui.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

/* ── per-section draw profiler (OTV_PROF=1) ──────────────────────────────
 * frame time is dominated by the CPU rasteriser, not by the GPU (upload and
 * swap are a few ms), so we need to know which draw stage eats the budget. */
static double prof_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static int prof_on(void)
{
	static int on = -1;
	if (on < 0)
		on = getenv("OTV_PROF") != NULL;
	return on;
}

static struct {
	double wall, screen, layers, hud, effects, cursor;
	double last_print;
	unsigned frames;
} prof;

#define MAX_LAYERS 8
#define HIST_MAX 16

static Layer *layers[MAX_LAYERS];
static int nlayers;
static char cur_id[16] = "home";
static char cur_p[48] = "";
static struct { char id[16]; char p[48]; } hist[HIST_MAX];
static int nhist;
static float enter_t0 = -1;

/* mem per screenKey (prototype `mem`) */
static struct { char key[64]; char k[48]; } mems[64];
static int nmems;

static void mem_set(const char *skey, const char *k)
{
	for (int i = 0; i < nmems; i++)
		if (!strcmp(mems[i].key, skey)) {
			snprintf(mems[i].k, sizeof(mems[i].k), "%s", k);
			return;
		}
	if (nmems >= 64)
		return;
	snprintf(mems[nmems].key, sizeof(mems[nmems].key), "%s", skey);
	snprintf(mems[nmems].k, sizeof(mems[nmems].k), "%s", k);
	nmems++;
}

static const char *mem_get(const char *skey)
{
	for (int i = 0; i < nmems; i++)
		if (!strcmp(mems[i].key, skey))
			return mems[i].k;
	return NULL;
}

/* ── toast / hud ───────────────────────────────────────────────────────── */
static struct { char msg[128]; char icon[24]; float until; bool on; } gtoast;
static float hud_until = 0;
static bool hud_on;

void toast(const char *msg, const char *icon)
{
	snprintf(gtoast.msg, sizeof(gtoast.msg), "%s", msg);
	snprintf(gtoast.icon, sizeof(gtoast.icon), "%s", icon ? icon : "check");
	gtoast.until = scene_now() + 2.2f;
	gtoast.on = true;
	scene_mark_dirty();
}

bool toast_on(void) { return gtoast.on && scene_now() < gtoast.until; }
const char *toast_msg(void) { return gtoast.msg; }
const char *toast_icon(void) { return gtoast.icon; }

void hud_show(void)
{
	hud_until = scene_now() + 1.5f;
	hud_on = true;
	scene_mark_dirty();
}
bool hud_on_now(void) { return hud_on && scene_now() < hud_until; }

/* ── damage tracking ─────────────────────────────────────────────────────
 * The launcher draws into a persistent CPU surface, so a frame only has to
 * repaint what changed. Two levels:
 *   - scene_mark_dirty(): anything can have changed -> full repaint.
 *   - the focus animation in tick_fps(): only the animating nodes' rects.
 * When only the second kind happened, the frame is clipped to the union of
 * those rects and the display backend uploads just those rows. */
static bool dmg_any;    /* something changed since the last frame */
static bool dmg_full;   /* the whole surface must be repainted */
static R dmg_r;

static void dmg_union(R r)
{
	if (dmg_full)
		return;
	if (!dmg_any) {
		dmg_r = r;
		dmg_any = true;
		return;
	}
	float x0 = dmg_r.x < r.x ? dmg_r.x : r.x;
	float y0 = dmg_r.y < r.y ? dmg_r.y : r.y;
	float x1 = dmg_r.x + dmg_r.w > r.x + r.w ? dmg_r.x + dmg_r.w : r.x + r.w;
	float y1 = dmg_r.y + dmg_r.h > r.y + r.h ? dmg_r.y + dmg_r.h : r.y + r.h;
	dmg_r = rrect(x0, y0, x1 - x0, y1 - y0);
}

/* ── time base ─────────────────────────────────────────────────────────── */
static float g_now;
float scene_now(void) { return g_now; }

/* ── layer helpers ─────────────────────────────────────────────────────── */
static Layer *scr; /* the base screen layer */

Layer *scene_top(void) { return nlayers ? layers[nlayers - 1] : scr; }
bool scene_in_layers(void) { return nlayers > 0; }
Layer *scene_screen_layer(void) { return scr; }
const char *scene_cur_id(void) { return cur_id; }
const char *scene_cur_p(void) { return cur_p; }
float scene_enter_t0(void) { return enter_t0; }

FNode *lnode(Layer *L, R r, const char *k, const char *act, bool def)
{
	if (L->ncnt >= L->ncap) {
		L->ncap = L->ncap ? L->ncap * 2 : 32;
		L->n = realloc(L->n, L->ncap * sizeof(FNode));
	}
	FNode *f = &L->n[L->ncnt++];
	memset(f, 0, sizeof(*f));
	f->r = r;
	snprintf(f->k, sizeof(f->k), "%s", k);
	snprintf(f->act, sizeof(f->act), "%s", act ? act : "");
	f->def = def;
	f->bump_t0 = -1;
	return f;
}

FNode *lnode_slider(Layer *L, R r, const char *k, const char *skey)
{
	FNode *f = lnode(L, r, k, "", false);
	f->skey = skey;
	return f;
}

void lnode_dis(FNode *f, const char *why)
{
	f->dis = true;
	if (why)
		snprintf(f->why, sizeof(f->why), "%s", why);
}

void lnode_menu(FNode *f, const char *m)
{
	if (m)
		snprintf(f->menu, sizeof(f->menu), "%s", m);
}

void lclear(Layer *L)
{
	dmg_any = true;
	dmg_full = true;	/* node set changes: anything could move */
	L->ncnt = 0;
	L->focus = -1;
	L->mem[0] = 0;
	L->scroll_y = 0;
	L->content_h = 0;
}

void lpush(Layer *L)
{
	if (nlayers >= MAX_LAYERS)
		return;
	scene_mark_dirty();
	L->focus = -1;
	L->enter_t0 = g_now;
	layers[nlayers++] = L;
	/* clear screen focus visuals */
	if (scr)
		for (int i = 0; i < scr->ncnt; i++)
			scr->n[i].fp = 0;
	lrestore(L, NULL);
}

void lpop(void)
{
	if (!nlayers)
		return;
	scene_mark_dirty();
	nlayers--;
	lrestore(nlayers ? layers[nlayers - 1] : scr,
		 nlayers ? layers[nlayers - 1]->mem : mem_get(screen_key_of(cur_id, cur_p)));
}

const char *screen_key_of(const char *id, const char *p)
{
	static char buf[64];
	snprintf(buf, sizeof(buf), "%s|%s", id, p);
	return buf;
}

void lpop_all(void)
{
	while (nlayers)
		lpop();
}

void lscroll_keep(Layer *L, R region, int content_h)
{
	L->sreg = region;
	L->content_h = content_h;
}

static void focus_apply(Layer *L, int idx)
{
	if (L->focus >= 0 && L->focus != idx)
		; /* fp animates back in tick */
	L->focus = idx;
	FNode *f = &L->n[idx];

	/* the screen's onFocus hook runs first (may switch the page and rebuild
	 * the node array, so re-fetch afterwards) */
	if (!nlayers && scr && scr->onfocus && L == scr)
		scr->onfocus(f);
	f = &L->n[L->focus];
	if (nlayers)
		snprintf(layers[nlayers - 1]->mem, sizeof(layers[nlayers - 1]->mem), "%s", f->k);
	else {
		char sk[64];
		snprintf(sk, sizeof(sk), "%s", screen_key_of(cur_id, cur_p));
		mem_set(sk, f->k);
	}

	/* scrollIntoViewSmart: keep the node inside the scroll region (+margin) */
	int old_scroll = L->scroll_y;
	if (L->content_h > 0 && L->sreg.w > 0) {
		float m = 60;
		float t = f->r.y - L->scroll_y;
		float b = f->r.y + f->r.h - L->scroll_y;
		if (t < L->sreg.y + m)
			L->scroll_y -= (int)(L->sreg.y + m - t);
		else if (b > L->sreg.y + L->sreg.h - m)
			L->scroll_y += (int)(b - (L->sreg.y + L->sreg.h - m));
		int max_scroll = L->content_h - (int)L->sreg.h;
		if (max_scroll < 0) max_scroll = 0;
		if (L->scroll_y < 0) L->scroll_y = 0;
		if (L->scroll_y > max_scroll) L->scroll_y = max_scroll;
	}
	/* content scrolled: every node moved, the small focus rects are not
	 * enough to describe that */
	if (L->scroll_y != old_scroll)
		scene_mark_dirty();
}

void lrestore(Layer *L, const char *key)
{
	scene_mark_dirty();
	int idx = -1;
	if (key)
		for (int i = 0; i < L->ncnt && idx < 0; i++)
			if (!strcmp(L->n[i].k, key))
				idx = i;
	if (idx < 0)
		for (int i = 0; i < L->ncnt && idx < 0; i++)
			if (L->n[i].def)
				idx = i;
	if (idx < 0 && L->ncnt)
		idx = 0;
	L->focus = -1;
	if (idx >= 0)
		focus_apply(L, idx);
}

FNode *scene_focused(void){
	Layer *L = scene_top();
	return L && L->focus >= 0 ? &L->n[L->focus] : NULL;
}
static void activate(void); /* below: click-activate uses it */

/* ── pointer (mouse/touch): hover moves focus, click activates,
 *    right-click opens the item's options (prototype mouse support) ────── */
static float last_input = -1;
static float click_x, click_y;   /* last click position, for acts that need it */
static float ptr_x = -1, ptr_y;  /* software cursor (drawn by scene_draw) */

float scene_idle(void) { return last_input < 0 ? 0 : g_now - last_input; }
void scene_click_pos(float *x, float *y) { *x = click_x; *y = click_y; }

static int node_at(Layer *L, int x, int y)
{
	for (int i = L->ncnt - 1; i >= 0; i--) {
		R r = L->n[i].r;
		r.y -= L->scroll_y;
		if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h)
			return i;
	}
	return -1;
}

void scene_pointer(int x, int y, bool down, bool right, float now)
{
	g_now = now;
	last_input = now;
	sys_note_input();
	/* software cursor: track every move, redraw on visible change */
	if (ptr_x < 0 || x != (int)ptr_x || y != (int)ptr_y) {
		ptr_x = x;
		ptr_y = y;
		scene_mark_dirty();
	}
	if (!strcmp(cur_id, "standby")) {
		if (down)
			scene_home(); /* any input wakes the TV */
		return;
	}
	if (!strcmp(cur_id, "boot"))
		return;
	Layer *L = scene_top();
	if (!L)
		return;
	int hit = node_at(L, x, y);
	if (hit < 0)
		return; /* hover off items keeps the current focus (prototype) */
	if (L->focus != hit)
		focus_apply(L, hit);
	if (!down)
		return; /* hover */
	click_x = x;
	click_y = y;
	if (right) {
		/* same as holding OK on the remote */
		FNode *f = &L->n[hit];
		if (!f->dis)
			act_fire("options");
		return;
	}
	activate();
}

static void bump(void)
{
	FNode *f = scene_focused();
	if (f)
		f->bump_t0 = g_now;
}

/* prototype score() — exact port */
static float score(R a, R b, int dir, bool *ok)
{
	bool h = dir == GWK_LEFT || dir == GWK_RIGHT;
	bool fwd = dir == GWK_RIGHT || dir == GWK_DOWN;
	float a1 = h ? a.x : a.y, a2 = h ? a.x + a.w : a.y + a.h;
	float b1 = h ? b.x : b.y, b2 = h ? b.x + b.w : b.y + b.h;
	float c1 = h ? a.y : a.x, c2 = h ? a.y + a.h : a.x + a.w;
	float d1 = h ? b.y : b.x, d2 = h ? b.y + b.h : b.x + b.w;
	float ac = (a1 + a2) / 2, bc = (b1 + b2) / 2;
	if (fwd) {
		if (bc <= ac + 2 || b1 < a1 + 2) { *ok = false; return 0; }
	} else {
		if (bc >= ac - 2 || b2 > a2 - 2) { *ok = false; return 0; }
	}
	float primary = fwd ? (b1 - a2 > 0 ? b1 - a2 : 0) : (a1 - b2 > 0 ? a1 - b2 : 0);
	float ov = (c2 < d2 ? c2 : d2) - (c1 > d1 ? c1 : d1);
	float secondary = ov > 0 ? 0 : -ov;
	if (h && ov <= 0) { *ok = false; return 0; } /* same row always wins off-axis */
	float s = (ov > 0 ? 0 : 100000) + primary + secondary * 3 +
		  fabsf((c1 + c2) / 2 - (d1 + d2) / 2) * 0.12f;
	*ok = true;
	return s;
}

static void move_dir(int dir)
{
	Layer *L = scene_top();
	if (!L || L->focus < 0) {
		lrestore(L, NULL);
		return;
	}
	FNode *f = &L->n[L->focus];

	/* sliders: left/right adjust the value instead of moving */
	if ((dir == GWK_LEFT || dir == GWK_RIGHT) && f->skey) {
		slide_key(f->skey, dir == GWK_RIGHT ? 5 : -5, -1);
		if (!strcmp(f->skey, "vol")) {
			sv_seti("muted", 0);
			if (!nlayers || strcmp(layers[nlayers - 1]->name, "qp"))
				hud_show();
		}
		return;
	}

	/* screen-level move hook (settings sidebar/page handoff) */
	if (!nlayers && scr && scr->onmove && scr->onmove(dir))
		return;

	R a = f->r;
	float best_s = 1e30f; /* prototype starts at Infinity — scores are >= 0 */
	int best = -1;
	for (int i = 0; i < L->ncnt; i++) {
		if (i == L->focus)
			continue;
		bool ok;
		float s = score(a, L->n[i].r, dir, &ok);
		if (ok && s < best_s) {
			best_s = s;
			best = i;
		}
	}
	if (best >= 0) {
		focus_apply(L, best);
	} else {
		bump();
	}
}

/* ── navigation ────────────────────────────────────────────────────────── */
static void build_screen(bool anim)
{
	const Screen *S = screen_by_id(cur_id);
	if (!S)
		return;
	scr->draw = S->draw;
	scr->onmove = NULL;
	scr->onfocus = NULL;
	scr->onback = NULL;
	lclear(scr);
	S->build(scr, cur_p);
	/* settings screen hooks */
	if (!strcmp(cur_id, "settings"))
		settings_hooks(scr);
	if (anim)
		enter_t0 = g_now;
}

void scene_go(const char *id, const char *param)
{
	lpop_all();
	snprintf(hist[nhist].id, sizeof(hist[nhist].id), "%s", cur_id);
	snprintf(hist[nhist].p, sizeof(hist[nhist].p), "%s", cur_p);
	if (nhist < HIST_MAX)
		nhist++;
	snprintf(cur_id, sizeof(cur_id), "%s", id);
	snprintf(cur_p, sizeof(cur_p), "%s", param ? param : "");
	build_screen(true);
	lrestore(scr, mem_get(screen_key_of(cur_id, cur_p)));
}

void scene_back(void)
{
	if (nlayers) {
		lpop();
		return;
	}
	const Screen *S = screen_by_id(cur_id);
	if (S && S->back && S->back())
		return;
	if (!nhist) {
		if (strcmp(cur_id, "home"))
			scene_home();
		return;
	}
	nhist--;
	snprintf(cur_id, sizeof(cur_id), "%s", hist[nhist].id);
	snprintf(cur_p, sizeof(cur_p), "%s", hist[nhist].p);
	build_screen(true);
	lrestore(scr, mem_get(screen_key_of(cur_id, cur_p)));
}

void scene_home(void)
{
	lpop_all();
	nhist = 0;
	snprintf(cur_id, sizeof(cur_id), "home");
	cur_p[0] = 0;
	build_screen(true);
	lrestore(scr, mem_get("home|"));
}

void scene_refresh(void)
{
	if (!strcmp(cur_id, "settings") && settings_refresh_main())
		return;
	char k[48] = "";
	if (scr->focus >= 0)
		snprintf(k, sizeof(k), "%s", scr->n[scr->focus].k);
	build_screen(false);
	lrestore(scr, k[0] ? k : NULL);
}

void scene_mark_dirty(void)
{
	dmg_any = true;
	dmg_full = true;
}

void scene_request_redraw(void) { scene_mark_dirty(); }

/* ── keys ──────────────────────────────────────────────────────────────── */
static bool ok_down;
static float ok_t0;

static void activate(void)
{
	FNode *f = scene_focused();
	if (!f)
		return;
	if (f->dis) {
		if (f->why[0])
			toast(f->why, "info");
		return;
	}
	if (f->act[0])
		act_fire(f->act);
}

void scene_key(gw_key k, bool down, float now)
{
	g_now = now;
	last_input = now;
	sys_note_input();
	if (!strcmp(cur_id, "standby")) {
		if (down)
			scene_home(); /* any key wakes the TV */
		return;
	}
	if (!strcmp(cur_id, "boot"))
		return;
	/* per-screen key interception (the player seeks with ◀ ▶) */
	{
		const Screen *S = screen_by_id(cur_id);
		if (S && S->key && S->key(k, down, now))
			return;
	}
	if (k == GWK_OK) {
		if (down) {
			ok_down = true;
			ok_t0 = now;
		} else if (ok_down) {
			ok_down = false;
			if (now - ok_t0 < 0.55f)
				activate(); /* short press = OK; hold = options */
		}
		return;
	}
	if (!down)
		return;
	switch (k) {
	case GWK_UP: move_dir(GWK_UP); break;
	case GWK_DOWN: move_dir(GWK_DOWN); break;
	case GWK_LEFT: move_dir(GWK_LEFT); break;
	case GWK_RIGHT: move_dir(GWK_RIGHT); break;
	case GWK_BACK: scene_back(); break;
	case GWK_HOME: scene_home(); break;
	case GWK_MENU: act_fire("qp"); break;
	case GWK_VOLUP: slide_key("vol", 5, -1); sv_seti("muted", 0);
		gw_audio_volume_set(svi("vol")); hud_show(); break;
	case GWK_VOLDOWN: slide_key("vol", -5, -1); sv_seti("muted", 0);
		gw_audio_volume_set(svi("vol")); hud_show(); break;
	case GWK_MUTE: { int mu = svi("muted") ? 0 : 1; sv_seti("muted", mu);
		gw_audio_volume_set(mu ? 0 : svi("vol")); hud_show(); break; }
	default: break;
	}
}

/* hold OK for ~550ms → the focused item's options (prototype okTimer) */
static void check_ok_hold(float now)
{
	if (ok_down && now - ok_t0 >= 0.55f) {
		ok_down = false;
		FNode *f = scene_focused();
		if (f && !f->dis && f->act[0])
			act_fire("options");
	}
}

/* ── tick: timers, fp animation, dirty tracking ────────────────────────── */
static void tick_fps(Layer *L, float dt)
{
	for (int i = 0; i < L->ncnt; i++) {
		FNode *f = &L->n[i];
		float target = L->focus == i ? 1 : 0;
		float rate = 1.0f / 0.18f;
		if (fabsf(f->fp - target) > 0.001f) {
			if (f->fp < target) f->fp += rate * dt;
			else f->fp -= rate * dt;
			if (f->fp > 1) f->fp = 1;
			if (f->fp < 0) f->fp = 0;
			/* The only sub-rect repaint: the node scales by up to
			 * 1+0.10*fp from its centre and draw_focus_ring adds a
			 * glow that reaches ~20 px out. Both nodes of a move
			 * animate (the old one back to 0), so the union covers
			 * the old and the new focus. */
			R r = f->r;
			r.y -= (float)L->scroll_y;
			float mx = r.w * 0.06f + 26, my = r.h * 0.06f + 26;
			dmg_union(rrect(r.x - mx, r.y - my, r.w + 2 * mx,
					r.h + 2 * my));
		}
	}
}

static float boot_t0 = -1;
static int last_min = -1;

void scene_tick(float now)
{
	float dt = now - g_now;
	if (dt < 0) dt = 0;
	if (dt > 0.1f) dt = 0.1f;
	g_now = now;
	check_ok_hold(now);
	/* the boot screen hands over to Home on its own */
	if (boot_t0 >= 0 && now - boot_t0 > 1.8f) {
		boot_t0 = -1;
		scene_home();
	}
	/* keep the clock fresh (minute rollover) */
	int h, m, s, wd, day, mon, year;
	gw_time_parts(&h, &m, &s, &wd, &day, &mon, &year);
	(void)h; (void)s; (void)wd; (void)day; (void)mon; (void)year;
	if (m != last_min) {
		last_min = m;
		scene_mark_dirty();
	}
	for (int i = 0; i <= nlayers; i++)
		if (i == 0) tick_fps(scr, dt);
		else tick_fps(layers[i - 1], dt);
	if (gtoast.on && now >= gtoast.until) {
		gtoast.on = false;
		scene_mark_dirty();
	}
	if (hud_on && now >= hud_until) {
		hud_on = false;
		scene_mark_dirty();
	}
	/* per-screen tick (self-driven animations, e.g. the player) */
	const Screen *S = screen_by_id(cur_id);
	if (S && S->tick)
		S->tick(now);
	if (enter_t0 >= 0 && now - enter_t0 < 0.3f)
		scene_mark_dirty();
	sys_tick(now); /* wifi/bt/update busy state machines (sys.c) */
}

static int bench = -1;

/* Should the loop draw this frame? The damage is left in place for
 * scene_damage() and cleared by scene_damage_done() after presenting. */
bool scene_dirty(float now, float *next_wake)
{
	(void)now;
	*next_wake = 0.25f;
	/* OTV_BENCH=1 repaints every frame: measures sustained animation cost
	 * (the honest number — an idle launcher draws nothing at all) */
	if (bench < 0)
		bench = getenv("OTV_BENCH") != NULL;
	if (bench) {
		*next_wake = 0.016f;
		return true;
	}
	if (dmg_any) {
		*next_wake = 0.016f;
		return true;
	}
	if (toast_on() || hud_on_now())
		*next_wake = 0.25f;
	return false;
}

/* What must be repainted this frame. Returns true when the whole surface
 * needs a repaint (and fills *out with the full rect), false when only the
 * returned rect is dirty. */
bool scene_damage(R *out)
{
	if (bench || dmg_full || !dmg_any) {
		*out = rrect(0, 0, OTV_W, OTV_H);
		return true;
	}
	float x0 = floorf(dmg_r.x), y0 = floorf(dmg_r.y);
	float x1 = ceilf(dmg_r.x + dmg_r.w), y1 = ceilf(dmg_r.y + dmg_r.h);
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > OTV_W) x1 = OTV_W;
	if (y1 > OTV_H) y1 = OTV_H;
	/* a tiny rect is not worth a second upload or a second present path */
	if (x1 - x0 < 4 || y1 - y0 < 4) {
		*out = rrect(0, 0, OTV_W, OTV_H);
		return true;
	}
	*out = rrect(x0, y0, x1 - x0, y1 - y0);
	return false;
}

void scene_damage_done(void)
{
	dmg_any = false;
	dmg_full = false;
}

/* ── effects (applyEffects): backlight dim, night light, colour temp ───── */
void scene_effects(gw_surface *s)
{
	/* Compose the three tints into one src-over colour, then let the display
	 * backend mix it during compositing (GPU: free). Only fall back to a
	 * full-screen CPU alpha blend when the backend says it can't. */
	float tr = 0, tg = 0, tb = 0, ta = 0;
	int any = 0;
#define TINT_OVER(r_, g_, b_, a_) do {						\
	float na = (a_) + ta * (1 - (a_));					\
	if (na > 0.0001f) {							\
		tr = ((r_) * (a_) + tr * ta * (1 - (a_))) / na;			\
		tg = ((g_) * (a_) + tg * ta * (1 - (a_))) / na;			\
		tb = ((b_) * (a_) + tb * ta * (1 - (a_))) / na;			\
	}									\
	ta = na;								\
	any = 1;								\
} while (0)

	int bl = svi("backlight");
	if (bl < 100) {
		float a = (100 - bl) * 0.65f / 100;
		TINT_OVER(0.f, 0.f, 0.f, a);
	}
	if (sv_true("nightLight")) {
		float a = 0.06f + svi("nightStr") * 0.0024f;
		TINT_OVER(255.f / 255, 150.f / 255, 60.f / 255, a);
	}
	if (!strcmp(sv("colorTemp"), "Warm"))
		TINT_OVER(255.f / 255, 176.f / 255, 102.f / 255, 0.35f);
	else if (!strcmp(sv("colorTemp"), "Cool"))
		TINT_OVER(127.f / 255, 178.f / 255, 255.f / 255, 0.35f);
#undef TINT_OVER

	if (!any)
		return;
	if (gw_display_tint((int)(tr * 255 + 0.5f), (int)(tg * 255 + 0.5f),
			    (int)(tb * 255 + 0.5f), (int)(ta * 255 + 0.5f)))
		return;

	/* software path (drm/null backends): replay the layers as alpha fills */
	if (ta <= 0)
		return;
	if (bl < 100) {
		Col c = { 0, 0, 0, (uint8_t)((100 - bl) * 0.65f * 255 / 100) };
		gfx_fill(s, rrect(0, 0, s->w, s->h), c);
	}
	if (sv_true("nightLight")) {
		float a = 0.06f + svi("nightStr") * 0.0024f;
		gfx_fill(s, rrect(0, 0, s->w, s->h), (Col){ 255, 150, 60, (uint8_t)(a * 255) });
	}
	if (!strcmp(sv("colorTemp"), "Warm"))
		gfx_fill(s, rrect(0, 0, s->w, s->h), (Col){ 255, 176, 102, (uint8_t)(0.35f * 255) });
	else if (!strcmp(sv("colorTemp"), "Cool"))
		gfx_fill(s, rrect(0, 0, s->w, s->h), (Col){ 127, 178, 255, (uint8_t)(0.35f * 255) });
}

/* ── init / draw ──────────────────────────────────────────────────────── */
void scene_init(void)
{
	scr = calloc(1, sizeof(Layer));
	if (!scr)
		return;
	snprintf(scr->name, sizeof(scr->name), "screen");
	/* boot screen first; scene_tick hands over to Home after ~1.8 s */
	snprintf(cur_id, sizeof(cur_id), "boot");
	cur_p[0] = 0;
	build_screen(false);
	enter_t0 = g_now;
	boot_t0 = g_now;
	lrestore(scr, NULL);
}

void scene_focus_key(const char *key)
{
	if (!scr || !key || nlayers)
		return;
	for (int i = 0; i < scr->ncnt; i++)
		if (!strcmp(scr->n[i].k, key)) {
			focus_apply(scr, i);
			return;
		}
}

/* ── software cursor: a classic arrow with a dark outline, drawn on top of
 *    every frame. The guest owns the pointer with a tablet device — QEMU
 *    (and real hardware) show nothing unless we draw it. ────────────────── */
static void poly_span(gw_surface *s, const float *px, const float *py, int n, Col c)
{
	float miny = 1e9f, maxy = -1e9f;
	for (int i = 0; i < n; i++) {
		if (py[i] < miny) miny = py[i];
		if (py[i] > maxy) maxy = py[i];
	}
	for (int y = (int)miny; y <= (int)maxy; y++) {
		float xs[12];
		int nx = 0;
		float yy = y + 0.5f;
		for (int e = 0; e < n && nx < 12; e++) {
			int e2 = (e + 1) % n;
			float y1 = py[e], y2 = py[e2], x1 = px[e], x2 = px[e2];
			if ((yy >= y1 && yy < y2) || (yy >= y2 && yy < y1)) {
				float t = (yy - y1) / (y2 - y1);
				xs[nx++] = x1 + t * (x2 - x1);
			}
		}
		for (int i = 1; i < nx; i++) {
			float v = xs[i];
			int j = i - 1;
			while (j >= 0 && xs[j] > v) {
				xs[j + 1] = xs[j];
				j--;
			}
			xs[j + 1] = v;
		}
		for (int i = 0; i + 1 < nx; i += 2) {
			float w = xs[i + 1] - xs[i] + 1;
			gfx_fill(s, rrect(xs[i], y, w, 1), c);
		}
	}
}

static void cursor_draw(gw_surface *s)
{
	if (ptr_x < 0)
		return;
	/* classic arrow, ×1.5 for 1080p (≈ 28 px tall) */
	const float P[7][2] = {
		{ 0, 0 }, { 0, 16.5f }, { 3.7f, 13 }, { 6.5f, 19.4f },
		{ 8.9f, 18.4f }, { 6.1f, 12.7f }, { 12.3f, 12.7f },
	};
	float px[7], py[7];
	for (int i = 0; i < 7; i++) {
		px[i] = ptr_x + P[i][0] * 1.5f;
		py[i] = ptr_y + P[i][1] * 1.5f;
	}
	Col dk = { 5, 7, 13, 215 };
	for (int dx = -2; dx <= 2; dx += 2)
		for (int dy = -2; dy <= 2; dy += 2) {
			if (!dx && !dy)
				continue;
			float qx[7], qy[7];
			for (int i = 0; i < 7; i++) {
				qx[i] = px[i] + dx;
				qy[i] = py[i] + dy;
			}
			poly_span(s, qx, qy, 7, dk);
		}
	poly_span(s, px, py, 7, C_TEXT);
}

void scene_draw(gw_surface *s, float now)
{
	double t0 = prof_on() ? prof_ms() : 0, t1;

	gfx_clip_off();	/* start every frame at the base (damage) clip */
	draw_wallpaper(s);
	t1 = prof_on() ? prof_ms() : 0;
	if (prof_on())
		prof.wall = t1 - t0;

	/* screen enter: 260 ms fade (the slight scale of the prototype is
	 * skipped — a full-screen re-render per frame is too costly here) */
	float a = 1;
	if (enter_t0 >= 0) {
		float t = (now - enter_t0) / 0.26f;
		if (t <= 0)
			a = 0;
		else if (t < 1)
			a = t * t * (3 - 2 * t);
	}
	gfx_set_alpha(a);
	if (getenv("OTV_DBG"))
		fprintf(stderr, "scene_draw: cur=%s ncnt=%d nlayers=%d a=%.3f now=%.3f enter_t0=%.3f\n",
			cur_id, scr->ncnt, nlayers, a, now, enter_t0);
	if (scr->draw)
		scr->draw(s, scr, now);
	gfx_set_alpha(1);
	t0 = prof_on() ? prof_ms() : 0;
	if (prof_on())
		prof.screen = t0 - t1;

	/* overlays draw their own scrims */
	for (int i = 0; i < nlayers; i++)
		if (layers[i]->draw)
			layers[i]->draw(s, layers[i], now);
	t1 = prof_on() ? prof_ms() : 0;
	if (prof_on())
		prof.layers = t1 - t0;

	if (toast_on())
		draw_toast(s, now);
	if (hud_on_now())
		draw_hud(s, now);
	t0 = prof_on() ? prof_ms() : 0;
	if (prof_on())
		prof.hud = t0 - t1;

	scene_effects(s);
	t1 = prof_on() ? prof_ms() : 0;
	if (prof_on())
		prof.effects = t1 - t0;

	cursor_draw(s); /* the pointer is ours to draw (tablet devices) */
	gfx_clip_off();
	if (!prof_on())
		return;
	gfx_prof_frame();

	double t2 = prof_ms();
	prof.cursor = t2 - t1;
	prof.frames++;
	if (t2 - prof.last_print < 2000)
		return;
	prof.last_print = t2;
	fprintf(stderr,
		"otv: prof screen=%s wall=%.1f draw=%.1f layers=%.1f hud=%.1f "
		"effects=%.1f cursor=%.1f total=%.1fms (%.1f fps)\n",
		cur_id, prof.wall, prof.screen, prof.layers, prof.hud,
		prof.effects, prof.cursor,
		prof.wall + prof.screen + prof.layers + prof.hud + prof.effects +
			prof.cursor,
		prof.frames / 2.0);
	prof.frames = 0;
	gfx_prof_dump();
}
