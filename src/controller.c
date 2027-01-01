/*
spnav-onshape-bridge - bridges spacenavd 3D-mouse events to Onshape's
browser 3Dconnexion API on Linux.
Copyright (C) 2026 Sebastian Polster <polsterseb@protonmail.com>

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include "controller.h"
#include "wamp.h"
#include "mat4.h"
#include "cJSON.h"

#define CONTROLLER_URI "wss://127.51.68.120/3dconnexion3dcontroller/controller0"
#define UPDATE_URI     "wss://127.51.68.120/3dconnexion#update"

/* If the client never answers one of our self:read/self:update RPCs, the
 * chain below would otherwise wait forever - reported independently by
 * https://github.com/KittyCAD/modeling-app/issues/7169 ("It may process a
 * few events then just stop!") as a real failure mode of this same
 * proxy-server role, and a plausible explanation for the one unexplained
 * mid-session disconnect noted in BROWSER_TEST.md. */
#define CHAIN_TIMEOUT 10

/* Motion is integrated over time instead of applied as one fixed step per
 * update. Each update waits for several browser round trips, so the update
 * rate follows however busy Onshape's page happens to be; a fixed step per
 * update made speed follow it too, which showed up as stutter. Now every
 * step is scaled by the device time it covers: the sum of spacenavd's
 * per-event `period` (ms since the previous motion event) over all events
 * coalesced into it. Gains below are per REF_FRAME_MS, the update interval
 * the original per-update gains were tuned at, so rotation and zoom keep
 * their familiar speed at a given sensitivity. */
#define REF_FRAME_MS      (1000.0f / 30.0f)
#define DEFAULT_PERIOD_MS 16.0f   /* if spacenavd reports no period */
#define MAX_STEP_MS       100.0f  /* cap: one hiccup mustn't become a jump */
/* A gap this long between motion events, or this long since the last
 * finished update, starts a new gesture - which re-reads the view state
 * cached for the duration of one (see start_motion_chain()). */
#define GESTURE_GAP_MS    250.0f

/* Pan (x/y) and fly-forward speed is relative to what you're looking at
 * rather than a fixed distance in model units, which was far too fast when
 * zoomed in on a small part: PAN_GAIN view widths (orthographic) or
 * camera-to-model distances (perspective) per second per axis count, times
 * sensitivity. ~0.5 view widths/s at full deflection at sensitivity 0.2. */
#define PAN_GAIN 0.008f

enum hs_state { HS_WAIT_MOUSE, HS_WAIT_CONTROLLER, HS_READY };
enum chain_kind { CHAIN_NONE, CHAIN_MOTION, CHAIN_BUTTON };

enum chain_step {
	/* once per gesture, in this order (see gesture_setup_next()) */
	MSTEP_READ_EXTENTS, MSTEP_READ_PERSPECTIVE, MSTEP_READ_UP, MSTEP_READ_VIEWEXTENTS,
	/* every update */
	MSTEP_READ_AFFINE, MSTEP_WRITE_MOTION, MSTEP_WRITE_VIEWEXTENTS, MSTEP_WRITE_AFFINE,
	BSTEP_READ_EXTENTS, BSTEP_READ_FRONT, BSTEP_WRITE_AFFINE, BSTEP_WRITE_EXTENTS
};

#define MAX_PREFIXES 8
struct prefix_entry { char prefix[64]; char uri[256]; };

struct controller {
	controller_send_fn send;
	void *send_user;

	enum hs_state hs;
	int known_client;
	int subscribed;
	int focus;
	float sensitivity;
	enum controller_nav_mode nav_mode;
	int lock_horizon;
	/* world "up" for fly mode's horizon lock, read once per connection from
	 * views.front (its camera y axis) rather than assuming Onshape's Z-up */
	float world_up[3];
	int have_world_up;

	struct prefix_entry prefixes[MAX_PREFIXES];
	int nprefixes;

	enum chain_kind chain;
	enum chain_step step;
	char pending_call_id[19];
	time_t chain_started;

	struct sb_event active_ev;
	float active_dt_ms;
	struct sb_event pending_motion;
	float pending_dt_ms;
	int have_pending_motion;
	int have_pending_button;

	/* model.extents, view.perspective and (orthographic) view.extents are
	 * read once per gesture, not every update - halves the round trips per
	 * update. view.extents is then carried forward from our own writes. */
	int gesture_valid;
	double last_update_end; /* CLOCK_MONOTONIC seconds */

	float model_extents[6];
	int perspective;
	float curr_affine[16];
	float new_affine[16];
	float view_extents[6]; /* reused for new_extents once computed */
};

static void send_json(struct controller *c, char *json)
{
	if(!json) return;
	c->send(c->send_user, json, strlen(json));
	free(json);
}

static void rpc_read(struct controller *c, const char *prop)
{
	send_json(c, wamp_build_rpc_call(CONTROLLER_URI, "self:read", prop, NULL, c->pending_call_id));
}

static void rpc_write(struct controller *c, const char *prop, const cJSON *value)
{
	send_json(c, wamp_build_rpc_call(CONTROLLER_URI, "self:update", prop, value, c->pending_call_id));
}

static int json_to_floats(const cJSON *arr, float *out, int n)
{
	int i;
	if(!arr || !cJSON_IsArray(arr) || cJSON_GetArraySize(arr) < n) {
		return -1;
	}
	for(i = 0; i < n; i++) {
		cJSON *item = cJSON_GetArrayItem(arr, i);
		if(!cJSON_IsNumber(item)) return -1;
		out[i] = (float)item->valuedouble;
	}
	return 0;
}

static cJSON *floats_to_json(const float *in, int n)
{
	cJSON *arr = cJSON_CreateArray();
	int i;
	for(i = 0; i < n; i++) {
		cJSON_AddItemToArray(arr, cJSON_CreateNumber(in[i]));
	}
	return arr;
}

static void resolve_uri(struct controller *c, const char *uri, char *out, size_t outsz)
{
	const char *colon = strchr(uri, ':');
	const char *rest;
	size_t plen;
	int i;

	if(!colon) {
		snprintf(out, outsz, "%s", uri);
		return;
	}
	plen = (size_t)(colon - uri);
	rest = colon + 1;

	for(i = 0; i < c->nprefixes; i++) {
		if(strlen(c->prefixes[i].prefix) == plen &&
				strncmp(c->prefixes[i].prefix, uri, plen) == 0) {
			snprintf(out, outsz, "%s%s", c->prefixes[i].uri, rest);
			return;
		}
	}
	/* unknown prefix: matches spacenav-ws's resolve(), which does
	 * `prefixes.get(prefix, "") + res` - the "prefix:" part is dropped */
	snprintf(out, outsz, "%s", rest);
}

static double now_mono(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* Distance represented by "one view" for pan and fly-forward speed: the
 * visible width in orthographic view, the camera's distance to the model
 * centre in perspective (floored at a tenth of the model size, so you don't
 * grind to a halt when flying through the middle of it). */
static float view_scale(const struct controller *c)
{
	const float *e = c->model_extents;
	float d[3], dist, diag, w;
	int i;

	if(!c->perspective) {
		w = c->view_extents[3] - c->view_extents[0];
		return (isfinite(w) && w > 1e-6f) ? w : 1.0f;
	}
	for(i = 0; i < 3; i++) d[i] = c->curr_affine[12 + i] - (e[i] + e[i + 3]) * 0.5f;
	dist = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
	diag = sqrtf((e[3] - e[0]) * (e[3] - e[0]) + (e[4] - e[1]) * (e[4] - e[1]) +
			(e[5] - e[2]) * (e[5] - e[2]));
	if(!isfinite(diag) || diag < 1e-4f) diag = 1e-4f;
	if(!isfinite(dist) || dist < diag * 0.1f) dist = diag * 0.1f;
	return dist;
}

/* per-axis-count gains for the current update: degrees, and distance */
/* Fly mode in orthographic view can't move you closer, only zoom, and
 * turning the camera in place then sweeps the view across a distance that's
 * fixed in model units - so the further you zoom in, the more of the screen
 * the same twist sweeps. Scale turning by how much of the model is in view
 * instead: unchanged with the whole model on screen, proportionally gentler
 * zoomed in, never faster than that zoomed out. */
static float ortho_fly_rot_factor(const struct controller *c)
{
	const float *e = c->model_extents;
	float w = c->view_extents[3] - c->view_extents[0];
	float diag = sqrtf((e[3] - e[0]) * (e[3] - e[0]) + (e[4] - e[1]) * (e[4] - e[1]) +
			(e[5] - e[2]) * (e[5] - e[2]));
	float f;

	if(!isfinite(w) || !isfinite(diag) || w <= 0 || diag < 1e-6f) {
		return 1.0f;
	}
	f = w / diag;
	return f > 1.0f ? 1.0f : f < 0.001f ? 0.001f : f;
}

static float rot_gain(const struct controller *c)
{
	float k = 0.02f * c->sensitivity * (c->active_dt_ms / REF_FRAME_MS);
	if(c->nav_mode == NAV_MODE_FLY && !c->perspective) {
		k *= ortho_fly_rot_factor(c);
	}
	return k;
}

static float pan_gain(const struct controller *c)
{
	return PAN_GAIN * c->sensitivity * view_scale(c) * (c->active_dt_ms / 1000.0f);
}

/* Computes the new view.affine following controller.py's update_client
 * exactly (Gram-Schmidt instead of SVD for re-orthonormalization - see
 * mat4.c). Axis relabeling (ev->y/z swap) matches the cross-reference
 * between libspnav's wire parsing and spacenav-ws's raw-socket parsing:
 * spacenav-ws's "event.y" is libspnav's z, and its "event.z" is libspnav's y.
 */
static void compute_new_affine(struct controller *c, const struct sb_event *ev)
{
	float r_cam[9], r_cam_t[9], r_delta[9], tmp9[9], r_world[9];
	float rot_delta[16], trans_delta[16];
	float pivot[3], pivot_pos[16], pivot_neg[16];
	float tmp16a[16], tmp16b[16];

	float kr = rot_gain(c), kt = pan_gain(c);

	mat4_extract_orthonormal_rotation(r_cam, c->curr_affine);
	mat3_from_euler_xyz_deg(r_delta, ev->rx * kr, ev->ry * kr, -ev->rz * kr);
	mat3_transpose(r_cam_t, r_cam);
	mat3_mul(tmp9, r_cam, r_delta);
	mat3_mul(r_world, tmp9, r_cam_t);

	mat4_from_rot3(rot_delta, r_world);
	mat4_from_translation_row(trans_delta, -ev->x * kt, -ev->y * kt, ev->z * kt);

	pivot[0] = (c->model_extents[0] + c->model_extents[3]) * 0.5f;
	pivot[1] = (c->model_extents[1] + c->model_extents[4]) * 0.5f;
	pivot[2] = (c->model_extents[2] + c->model_extents[5]) * 0.5f;
	mat4_from_translation_row(pivot_pos, pivot[0], pivot[1], pivot[2]);
	mat4_from_translation_row(pivot_neg, -pivot[0], -pivot[1], -pivot[2]);

	/* new_affine = trans_delta @ curr_affine @ (pivot_neg @ rot_delta @ pivot_pos) */
	mat4_mul(tmp16a, pivot_neg, rot_delta);
	mat4_mul(tmp16b, tmp16a, pivot_pos);
	mat4_mul(tmp16a, c->curr_affine, tmp16b);
	mat4_mul(c->new_affine, trans_delta, tmp16a);
}

static float vdot3(const float *a, const float *b)
{
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void vcross3(float out[3], const float *a, const float *b)
{
	float r[3] = { a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0] };
	memcpy(out, r, sizeof r);
}

/* Removes roll from a camera orientation (rows = camera x/y/z axes in world
 * space, z pointing back towards the viewer) by rebuilding x and y around
 * the unchanged view axis, so screen-right stays horizontal. An upside-down
 * camera is levelled upside-down rather than flipped 180 degrees in one
 * frame. Looking (almost) straight up or down, where "level" is undefined,
 * it's left alone - that also lets you pitch back out of e.g. a Top view. */
static void level_horizon(float rot[9], const float up_in[3])
{
	float *x = rot, *y = rot + 3, *z = rot + 6;
	float up[3] = { up_in[0], up_in[1], up_in[2] };
	float nx[3], len;

	if(vdot3(y, up) < 0) {
		up[0] = -up[0]; up[1] = -up[1]; up[2] = -up[2];
	}
	vcross3(nx, up, z);
	len = sqrtf(vdot3(nx, nx));
	if(len < 0.05f) {
		return;
	}
	x[0] = nx[0] / len; x[1] = nx[1] / len; x[2] = nx[2] / len;
	vcross3(y, z, x);
}

/* Fly mode (roll removal optional, see controller_set_lock_horizon()).
 * Object mode above turns the camera by r_delta around the model
 * centre, which makes the *model* appear to turn by the inverse (following
 * your twist); here the camera turns by the inverse, r_delta^T, around its
 * own position, so the *view* follows your twist instead. Translation and
 * (in main chain) orthographic zoom are likewise inverted: pushing moves
 * the camera, so the scene slides the other way. */
static void compute_fly_affine(struct controller *c, const struct sb_event *ev)
{
	float r_cam[9], cam[9], r_delta[9], r_inv[9], rot[9];
	float kr = rot_gain(c), kt = pan_gain(c);
	float t[3];
	int i;

	mat4_extract_orthonormal_rotation(r_cam, c->curr_affine);
	mat3_transpose(cam, r_cam); /* rows: camera axes in world space */
	mat3_from_euler_xyz_deg(r_delta, ev->rx * kr, ev->ry * kr, -ev->rz * kr);
	mat3_transpose(r_inv, r_delta);
	mat3_mul(rot, r_inv, cam);
	if(c->lock_horizon) {
		level_horizon(rot, c->world_up);
	}

	t[0] = ev->x * kt;
	t[1] = ev->y * kt;
	t[2] = -ev->z * kt;

	for(i = 0; i < 3; i++) {
		c->new_affine[i * 4 + 0] = rot[i * 3 + 0];
		c->new_affine[i * 4 + 1] = rot[i * 3 + 1];
		c->new_affine[i * 4 + 2] = rot[i * 3 + 2];
		c->new_affine[i * 4 + 3] = c->curr_affine[i * 4 + 3];
		/* move along the new camera axes: position += t @ rot */
		c->new_affine[12 + i] = c->curr_affine[12 + i] +
				t[0] * rot[0 * 3 + i] + t[1] * rot[1 * 3 + i] + t[2] * rot[2 * 3 + i];
	}
	c->new_affine[15] = c->curr_affine[15];
}

/* Once view.affine for this update is in: compute the new view (and, in
 * orthographic view, the zoomed view.extents - pan speed uses the width
 * from before this update's zoom), then write them back. */
static void compute_update(struct controller *c)
{
	if(c->nav_mode == NAV_MODE_FLY) {
		compute_fly_affine(c, &c->active_ev);
	} else {
		compute_new_affine(c, &c->active_ev);
	}
	if(!c->perspective) {
		float scale = 1.0f + c->active_ev.z * 0.0002f * c->sensitivity *
				(c->active_dt_ms / REF_FRAME_MS) *
				(c->nav_mode == NAV_MODE_FLY ? -1.0f : 1.0f); /* fly: push in = zoom in */
		int i;
		for(i = 0; i < 6; i++) c->view_extents[i] *= scale;
	}
	c->step = MSTEP_WRITE_MOTION;
	cJSON *t = cJSON_CreateTrue();
	rpc_write(c, "motion", t);
	cJSON_Delete(t);
}

/* Walks the once-per-gesture reads that apply (world up only in fly mode
 * and only once per connection, view.extents only in orthographic view),
 * then starts the per-update part with view.affine. */
static void gesture_setup_next(struct controller *c)
{
	if(c->step < MSTEP_READ_UP && c->nav_mode == NAV_MODE_FLY && !c->have_world_up) {
		c->step = MSTEP_READ_UP;
		rpc_read(c, "views.front");
	} else if(c->step < MSTEP_READ_VIEWEXTENTS && !c->perspective) {
		c->step = MSTEP_READ_VIEWEXTENTS;
		rpc_read(c, "view.extents");
	} else {
		c->gesture_valid = 1;
		c->step = MSTEP_READ_AFFINE;
		rpc_read(c, "view.affine");
	}
}

static void start_motion_chain(struct controller *c, const struct sb_event *ev, float dt_ms)
{
	int fresh = c->gesture_valid && ev->period <= GESTURE_GAP_MS &&
			(now_mono() - c->last_update_end) * 1000.0 < GESTURE_GAP_MS;

	c->active_ev = *ev;
	/* first update of a gesture: `period` spans the idle time before it */
	c->active_dt_ms = fresh ? dt_ms : fminf(dt_ms, REF_FRAME_MS);
	c->chain = CHAIN_MOTION;
	c->chain_started = time(NULL);
	if(fresh) {
		c->step = MSTEP_READ_AFFINE;
		rpc_read(c, "view.affine");
	} else {
		c->gesture_valid = 0;
		c->step = MSTEP_READ_EXTENTS;
		rpc_read(c, "model.extents");
	}
}

static void start_button_chain(struct controller *c)
{
	c->chain = CHAIN_BUTTON;
	c->gesture_valid = 0; /* the reset rewrites view.extents */
	c->step = BSTEP_READ_EXTENTS;
	c->chain_started = time(NULL);
	rpc_read(c, "model.extents");
}

static void chain_finished(struct controller *c)
{
	c->chain = CHAIN_NONE;
	if(c->have_pending_button) {
		c->have_pending_button = 0;
		c->have_pending_motion = 0; /* a view reset supersedes queued motion */
		c->pending_dt_ms = 0;
		start_button_chain(c);
	} else if(c->have_pending_motion) {
		c->have_pending_motion = 0;
		start_motion_chain(c, &c->pending_motion, c->pending_dt_ms);
		c->pending_dt_ms = 0;
	}
}

static void advance_motion_chain(struct controller *c, const cJSON *result)
{
	switch(c->step) {
	case MSTEP_READ_EXTENTS:
		if(json_to_floats(result, c->model_extents, 6) != 0) { chain_finished(c); return; }
		c->step = MSTEP_READ_PERSPECTIVE;
		rpc_read(c, "view.perspective");
		break;

	case MSTEP_READ_PERSPECTIVE:
		c->perspective = cJSON_IsTrue(result) || (cJSON_IsNumber(result) && result->valuedouble != 0);
		gesture_setup_next(c);
		break;

	case MSTEP_READ_UP: {
		float front[16], len;
		c->have_world_up = 1; /* don't retry every gesture if this failed */
		if(json_to_floats(result, front, 16) == 0) {
			memcpy(c->world_up, front + 4, sizeof c->world_up);
		}
		len = sqrtf(vdot3(c->world_up, c->world_up));
		if(!isfinite(len) || len < 1e-6f) {
			c->world_up[0] = 0; c->world_up[1] = 0; c->world_up[2] = 1; /* Onshape's Top plane is XY */
		} else {
			c->world_up[0] /= len; c->world_up[1] /= len; c->world_up[2] /= len;
		}
		gesture_setup_next(c);
		break;
	}

	case MSTEP_READ_VIEWEXTENTS:
		if(json_to_floats(result, c->view_extents, 6) != 0) { chain_finished(c); return; }
		gesture_setup_next(c);
		break;

	case MSTEP_READ_AFFINE:
		if(json_to_floats(result, c->curr_affine, 16) != 0) {
			c->gesture_valid = 0;
			chain_finished(c);
			return;
		}
		compute_update(c);
		break;

	case MSTEP_WRITE_MOTION:
		if(!c->perspective) {
			cJSON *ext = floats_to_json(c->view_extents, 6);
			c->step = MSTEP_WRITE_VIEWEXTENTS;
			rpc_write(c, "view.extents", ext);
			cJSON_Delete(ext);
		} else {
			cJSON *aff = floats_to_json(c->new_affine, 16);
			c->step = MSTEP_WRITE_AFFINE;
			rpc_write(c, "view.affine", aff);
			cJSON_Delete(aff);
		}
		break;

	case MSTEP_WRITE_VIEWEXTENTS: {
		cJSON *aff = floats_to_json(c->new_affine, 16);
		c->step = MSTEP_WRITE_AFFINE;
		rpc_write(c, "view.affine", aff);
		cJSON_Delete(aff);
		break;
	}

	case MSTEP_WRITE_AFFINE:
		c->last_update_end = now_mono();
		chain_finished(c);
		break;

	default:
		chain_finished(c);
	}
}

static void advance_button_chain(struct controller *c, const cJSON *result)
{
	switch(c->step) {
	case BSTEP_READ_EXTENTS:
		if(json_to_floats(result, c->model_extents, 6) != 0) { chain_finished(c); return; }
		c->step = BSTEP_READ_FRONT;
		rpc_read(c, "views.front");
		break;

	case BSTEP_READ_FRONT:
		/* forward the front-view matrix straight back as the new affine,
		 * no need to round-trip it through our own float array */
		c->step = BSTEP_WRITE_AFFINE;
		rpc_write(c, "view.affine", result);
		break;

	case BSTEP_WRITE_AFFINE: {
		float scaled[6];
		int i;
		cJSON *ext;
		for(i = 0; i < 6; i++) scaled[i] = c->model_extents[i] * 1.2f;
		ext = floats_to_json(scaled, 6);
		c->step = BSTEP_WRITE_EXTENTS;
		rpc_write(c, "view.extents", ext);
		cJSON_Delete(ext);
		break;
	}

	case BSTEP_WRITE_EXTENTS:
		chain_finished(c);
		break;

	default:
		chain_finished(c);
	}
}

struct controller *controller_create(controller_send_fn send, void *send_user)
{
	struct controller *c = calloc(1, sizeof *c);
	char session_id[17];
	char *welcome;

	if(!c) {
		return NULL;
	}

	c->send = send;
	c->send_user = send_user;
	c->hs = HS_WAIT_MOUSE;
	c->sensitivity = CONTROLLER_DEFAULT_SENSITIVITY;
	c->nav_mode = CONTROLLER_DEFAULT_NAV_MODE;
	c->world_up[2] = 1; /* until views.front has been read */
	c->lock_horizon = CONTROLLER_DEFAULT_LOCK_HORIZON;

	wamp_gen_id(session_id, 16);
	welcome = wamp_build_welcome(session_id, "spnav-onshape-bridge v0.1");
	send_json(c, welcome);
	return c;
}

int controller_set_sensitivity(struct controller *c, float sensitivity)
{
	if(!isfinite(sensitivity) || sensitivity < 0.01f || sensitivity > 10.0f)
		return -1;
	c->sensitivity = sensitivity;
	return 0;
}

void controller_set_nav_mode(struct controller *c, enum controller_nav_mode mode)
{
	c->nav_mode = mode == NAV_MODE_FLY ? NAV_MODE_FLY : NAV_MODE_OBJECT;
	c->gesture_valid = 0; /* fly may still need world up */
}

void controller_set_lock_horizon(struct controller *c, int lock)
{
	c->lock_horizon = lock != 0;
}

const char *controller_nav_mode_name(enum controller_nav_mode mode)
{
	return mode == NAV_MODE_FLY ? "fly" : "object";
}

int controller_nav_mode_parse(const char *name, enum controller_nav_mode *out)
{
	if(!name) return -1;
	if(strcmp(name, "object") == 0) { *out = NAV_MODE_OBJECT; return 0; }
	if(strcmp(name, "fly") == 0) { *out = NAV_MODE_FLY; return 0; }
	return -1;
}

void controller_destroy(struct controller *c)
{
	free(c);
}

static const char *json_str(cJSON *arr, int idx)
{
	cJSON *item = cJSON_GetArrayItem(arr, idx);
	return (item && cJSON_IsString(item)) ? item->valuestring : NULL;
}

static int known_client_name(const char *name)
{
	return name && (strcmp(name, "Onshape") == 0 || strcmp(name, "WebThreeJS Sample") == 0);
}

int controller_on_message(struct controller *c, const char *json, size_t len)
{
	cJSON *root = cJSON_ParseWithLength(json, len);
	int type;
	int rc = 0;

	if(!root || !cJSON_IsArray(root) || cJSON_GetArraySize(root) < 1) {
		cJSON_Delete(root);
		return -1;
	}
	{
		cJSON *t = cJSON_GetArrayItem(root, 0);
		if(!cJSON_IsNumber(t)) { cJSON_Delete(root); return -1; }
		type = (int)t->valuedouble;
	}

	switch(type) {
	case WAMP_PREFIX: {
		const char *prefix = json_str(root, 1);
		const char *uri = json_str(root, 2);
		if(prefix && uri && c->nprefixes < MAX_PREFIXES) {
			snprintf(c->prefixes[c->nprefixes].prefix, sizeof c->prefixes[0].prefix, "%s", prefix);
			snprintf(c->prefixes[c->nprefixes].uri, sizeof c->prefixes[0].uri, "%s", uri);
			c->nprefixes++;
		}
		break;
	}

	case WAMP_CALL: {
		const char *call_id = json_str(root, 1);
		const char *proc_uri = json_str(root, 2);

		if(!call_id || !proc_uri) { rc = -1; break; }

		if(c->hs == HS_WAIT_MOUSE) {
			const char *a0 = json_str(root, 3);
			if(strcmp(proc_uri, "3dx_rpc:create") != 0 || !a0 ||
					strcmp(a0, "3dconnexion:3dmouse") != 0) {
				rc = -1;
				break;
			}
			cJSON *result = cJSON_CreateObject();
			cJSON_AddStringToObject(result, "connexion", "mouse0");
			send_json(c, wamp_build_callresult(call_id, result));
			cJSON_Delete(result);
			c->hs = HS_WAIT_CONTROLLER;

		} else if(c->hs == HS_WAIT_CONTROLLER) {
			const char *a0 = json_str(root, 3);
			const char *a1 = json_str(root, 4);
			cJSON *metadata = cJSON_GetArrayItem(root, 5);
			if(strcmp(proc_uri, "3dx_rpc:create") != 0 || !a0 || !a1 ||
					strcmp(a0, "3dconnexion:3dcontroller") != 0 ||
					strcmp(a1, "mouse0") != 0) {
				rc = -1;
				break;
			}
			if(metadata && cJSON_IsObject(metadata)) {
				cJSON *name = cJSON_GetObjectItemCaseSensitive(metadata, "name");
				c->known_client = known_client_name(cJSON_IsString(name) ? name->valuestring : NULL);
				if(!c->known_client) {
					fprintf(stderr, "warning: unrecognized client '%s', "
							"will not forward mouse events to it\n",
							cJSON_IsString(name) ? name->valuestring : "?");
				}
			}
			cJSON *result = cJSON_CreateObject();
			cJSON_AddStringToObject(result, "instance", "controller0");
			send_json(c, wamp_build_callresult(call_id, result));
			cJSON_Delete(result);
			c->hs = HS_READY;

		} else {
			char resolved[320];
			resolve_uri(c, proc_uri, resolved, sizeof resolved);
			if(strcmp(resolved, UPDATE_URI) == 0) {
				cJSON *arg0 = cJSON_GetArrayItem(root, 3);
				if(arg0 && cJSON_IsObject(arg0)) {
					cJSON *focus = cJSON_GetObjectItemCaseSensitive(arg0, "focus");
					if(focus) c->focus = cJSON_IsTrue(focus);
				}
				send_json(c, wamp_build_callresult(call_id, NULL));
			} else {
				char desc[256];
				snprintf(desc, sizeof desc, "RPC '%s' not registered", proc_uri);
				send_json(c, wamp_build_callerror(call_id, "wamp.error.not_found", desc));
			}
		}
		break;
	}

	case WAMP_SUBSCRIBE: {
		const char *topic = json_str(root, 1);
		if(topic) {
			char resolved[320];
			resolve_uri(c, topic, resolved, sizeof resolved);
			if(strcmp(resolved, CONTROLLER_URI) == 0) {
				c->subscribed = 1;
				c->focus = 1;
			}
		}
		break;
	}

	case WAMP_CALLRESULT:
	case WAMP_CALLERROR: {
		const char *call_id = json_str(root, 1);
		if(c->chain != CHAIN_NONE && call_id && strcmp(call_id, c->pending_call_id) == 0) {
			if(type == WAMP_CALLERROR) {
				chain_finished(c);
			} else {
				cJSON *result = cJSON_GetArrayItem(root, 2);
				if(c->chain == CHAIN_MOTION) advance_motion_chain(c, result);
				else advance_button_chain(c, result);
			}
		}
		break;
	}

	default:
		break;
	}

	cJSON_Delete(root);
	return rc;
}

void controller_on_spnav_event(struct controller *c, const struct sb_event *ev)
{
	float dt = 0;

	if(c->hs != HS_READY || !c->known_client || !c->subscribed || !c->focus) {
		return;
	}

	if(c->chain != CHAIN_NONE && time(NULL) - c->chain_started >= CHAIN_TIMEOUT) {
		/* The client never answered - see CHAIN_TIMEOUT's comment. Without
		 * this, every future motion/button event would just queue up behind
		 * a chain that can never finish, silently wedging this connection
		 * until the client reconnects. Abandon it and start fresh instead. */
		fprintf(stderr, "warning: RPC chain timed out waiting for a client response, resetting\n");
		c->chain = CHAIN_NONE;
		c->have_pending_motion = 0;
		c->have_pending_button = 0;
		c->pending_dt_ms = 0;
		c->gesture_valid = 0;
	}

	if(ev->type == SB_EVENT_MOTION) {
		/* device time this event covers; an idle gap before it counts as
		 * one nominal frame, not the whole pause */
		dt = ev->period == 0 ? DEFAULT_PERIOD_MS :
				ev->period > GESTURE_GAP_MS ? REF_FRAME_MS : (float)ev->period;
	}

	if(c->chain != CHAIN_NONE) {
		if(ev->type == SB_EVENT_MOTION) {
			/* keep the latest deflection, but the time of all of them */
			unsigned int gap = c->have_pending_motion && c->pending_motion.period > ev->period ?
					c->pending_motion.period : ev->period;
			c->pending_motion = *ev;
			c->pending_motion.period = gap; /* remember a gesture start */
			c->pending_dt_ms = fminf(c->pending_dt_ms + dt, MAX_STEP_MS);
			c->have_pending_motion = 1;
		} else {
			c->have_pending_button = 1;
		}
		return;
	}

	if(ev->type == SB_EVENT_MOTION) {
		start_motion_chain(c, ev, fminf(dt, MAX_STEP_MS));
	} else {
		start_button_chain(c);
	}
}
