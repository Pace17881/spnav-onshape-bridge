#include <stdio.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "controller.h"
#include "cJSON.h"

static struct controller *g_ctrl;
static char g_last_affine_write[4096];
static int g_write_count;
static double g_last_extent;
static int g_perspective;
static double g_view_half = 10; /* fake view.extents half-width (x) */
static int g_rpc_count;
/* when set, the fake client doesn't answer the next RPC until release() */
static int g_hold;
static char g_held_id[32], g_held_prop[64];

/* must match src/controller.c */
#define REF_FRAME_MS (1000.0 / 30.0)
#define PAN_GAIN 0.008
#define DEG (3.141592653589793 / 180.0)

static const cJSON *fake_value_for(const char *prop)
{
	static cJSON *identity, *extents, *perspective_false, *perspective_true;
	if(!identity) {
		identity = cJSON_Parse("[1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1]");
		extents = cJSON_Parse("[-10,-5,-8, 10,5,8]");
		perspective_false = cJSON_CreateFalse();
		perspective_true = cJSON_CreateTrue();
	}
	if(strcmp(prop, "model.extents") == 0)
		return extents;
	if(strcmp(prop, "view.extents") == 0) {
		static cJSON *view;
		cJSON_Delete(view);
		view = cJSON_CreateArray();
		double v[6] = { -g_view_half, -5, -8, g_view_half, 5, 8 };
		for(int i = 0; i < 6; i++) cJSON_AddItemToArray(view, cJSON_CreateNumber(v[i]));
		return view;
	}
	if(strcmp(prop, "view.affine") == 0 || strcmp(prop, "views.front") == 0)
		return identity;
	if(strcmp(prop, "view.perspective") == 0)
		return g_perspective ? perspective_true : perspective_false;
	return NULL;
}

/* Acts as a scripted fake Onshape client: whenever the controller sends an
 * EVENT-wrapped self:read/self:update RPC, immediately synthesize and feed
 * back a plausible CALLRESULT, so the whole chain runs to completion inside
 * this single-threaded test. */
static void fake_send(void *user, const char *json, size_t len)
{
	(void)user;
	printf(">>> %.*s\n", (int)len, json);

	cJSON *root = cJSON_ParseWithLength(json, len);
	if(!root)
		return;
	int type = (int)cJSON_GetArrayItem(root, 0)->valuedouble;
	if(type == 8 /* EVENT */) {
		cJSON *inner = cJSON_GetArrayItem(root, 2);
		const char *call_id = cJSON_GetArrayItem(inner, 1)->valuestring;
		const char *kind = cJSON_GetArrayItem(inner, 2)->valuestring;
		const char *prop = cJSON_GetArrayItem(inner, 4)->valuestring;
		g_rpc_count++;
		if(g_hold) {
			snprintf(g_held_id, sizeof g_held_id, "%s", call_id);
			snprintf(g_held_prop, sizeof g_held_prop, "%s", prop);
			cJSON_Delete(root);
			return;
		}

		if(strcmp(kind, "self:update") == 0 && strcmp(prop, "view.extents") == 0)
			g_last_extent = cJSON_GetArrayItem(cJSON_GetArrayItem(inner, 5), 3)->valuedouble;

		if(strcmp(kind, "self:update") == 0 && strcmp(prop, "view.affine") == 0) {
			cJSON *val = cJSON_GetArrayItem(inner, 5);
			char *s = cJSON_PrintUnformatted(val);
			snprintf(g_last_affine_write, sizeof g_last_affine_write, "%s", s);
			free(s);
			g_write_count++;
		}

		cJSON *reply = cJSON_CreateArray();
		cJSON_AddItemToArray(reply, cJSON_CreateNumber(3)); /* CALLRESULT */
		cJSON_AddItemToArray(reply, cJSON_CreateString(call_id));
		const cJSON *fv = fake_value_for(prop);
		cJSON_AddItemToArray(reply, fv ? cJSON_Duplicate(fv, 1) : cJSON_CreateTrue());
		char *reply_json = cJSON_PrintUnformatted(reply);
		printf("<<< %s\n", reply_json);
		controller_on_message(g_ctrl, reply_json, strlen(reply_json));
		free(reply_json);
		cJSON_Delete(reply);
	}
	cJSON_Delete(root);
}

static void release(void)
{
	char reply[256];
	const cJSON *fv = fake_value_for(g_held_prop);
	char *v = fv ? cJSON_PrintUnformatted(fv) : NULL;
	g_hold = 0;
	snprintf(reply, sizeof reply, "[3,\"%s\",%s]", g_held_id, v ? v : "true");
	free(v);
	controller_on_message(g_ctrl, reply, strlen(reply));
}

static void feed(const char *msg)
{
	printf("--- feeding: %s\n", msg);
	int rc = controller_on_message(g_ctrl, msg, strlen(msg));
	assert(rc == 0);
}

int main(void)
{
	g_ctrl = controller_create(fake_send, NULL);

	feed("[1, \"ctrl\", \"wss://127.51.68.120/3dconnexion3dcontroller/\"]");
	feed("[2, \"C1\", \"3dx_rpc:create\", \"3dconnexion:3dmouse\", \"1.7.14\"]");
	feed("[2, \"C2\", \"3dx_rpc:create\", \"3dconnexion:3dcontroller\", \"mouse0\", "
		 "{\"name\": \"Onshape\", \"version\": \"1.7.14\"}]");
	feed("[5, \"ctrl:controller0\"]"); /* SUBSCRIBE */

	printf("\n=== sending a motion event (orthographic path) ===\n");
	struct sb_event ev = {0};
	ev.type = SB_EVENT_MOTION;
	ev.x = 40;
	ev.y = -15;
	ev.z = 22;
	ev.rx = 12;
	ev.ry = -7;
	ev.rz = 3;
	ev.period = 16;
	controller_on_spnav_event(g_ctrl, &ev);

	assert(g_write_count == 1);
	assert(strcmp(g_last_affine_write, "[1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1]") != 0);
	printf("\nwrite_count=%d\nlast view.affine write: %s\n", g_write_count, g_last_affine_write);

	printf("\n=== sending a button event ===\n");
	struct sb_event bev = {0};
	bev.type = SB_EVENT_BUTTON;
	bev.bnum = 0;
	bev.pressed = 1;
	controller_on_spnav_event(g_ctrl, &bev);

	printf("\n=== unknown origin client should still complete handshake but be muted ===\n");
	struct controller *c2 = controller_create(fake_send, NULL);
	assert(g_write_count == 2);
	assert(strcmp(g_last_affine_write, "[1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1]") == 0);
	struct controller *saved = g_ctrl;
	g_ctrl = c2;
	feed("[1, \"ctrl\", \"wss://127.51.68.120/3dconnexion3dcontroller/\"]");
	feed("[2, \"U1\", \"3dx_rpc:create\", \"3dconnexion:3dmouse\"]");
	feed("[2, \"U2\", \"3dx_rpc:create\", \"3dconnexion:3dcontroller\", \"mouse0\", "
		 "{\"name\":\"Unknown\"}]");
	feed("[5, \"ctrl:controller0\"]");
	controller_on_spnav_event(c2, &ev);
	assert(g_write_count == 2);
	assert(controller_on_message(c2, "invalid", 7) == -1);
	controller_destroy(c2);
	g_ctrl = saved;

	/* Gains, against independently calculated values. Events with a
	 * period above the gesture gap start a new gesture, whose first update
	 * covers exactly one reference frame - deterministic regardless of
	 * how fast this test runs. Orthographic fake view: 20 wide. */
	struct sb_event move = {0};
	move.type = SB_EVENT_MOTION;
	move.period = 1000;
	move.x = 100;
	move.z = 100;
	double pan = 100 * PAN_GAIN * 0.35 * 20 / 30.0; /* view-relative, per second */
	controller_on_spnav_event(g_ctrl, &move);
	cJSON *aff = cJSON_Parse(g_last_affine_write);
	assert(fabs(cJSON_GetArrayItem(aff, 12)->valuedouble + pan) < 1e-5);
	assert(fabs(cJSON_GetArrayItem(aff, 14)->valuedouble - pan) < 1e-5);
	assert(fabs(g_last_extent - 10.07) < 1e-5); /* zoom unchanged per ref frame */
	cJSON_Delete(aff);

	assert(controller_set_sensitivity(g_ctrl, 1.0f) == 0);
	assert(controller_set_sensitivity(g_ctrl, 0) == -1);
	assert(controller_set_sensitivity(g_ctrl, -1) == -1);
	assert(controller_set_sensitivity(g_ctrl, NAN) == -1);
	assert(controller_set_sensitivity(g_ctrl, INFINITY) == -1);
	assert(controller_set_sensitivity(g_ctrl, 11) == -1);
	controller_on_spnav_event(g_ctrl, &move);
	aff = cJSON_Parse(g_last_affine_write);
	assert(fabs(cJSON_GetArrayItem(aff, 12)->valuedouble + pan / 0.35) < 1e-5);
	assert(fabs(g_last_extent - 10.2) < 1e-5);
	cJSON_Delete(aff);

	move.x = move.z = 0;
	move.rz = 100;
	controller_on_spnav_event(g_ctrl, &move);
	aff = cJSON_Parse(g_last_affine_write);
	assert(fabs(fabs(cJSON_GetArrayItem(aff, 1)->valuedouble) - sin(2.0 * DEG)) < 1e-6);
	cJSON_Delete(aff);
	assert(controller_set_sensitivity(g_ctrl, 0.35f) == 0);
	controller_on_spnav_event(g_ctrl, &move);
	aff = cJSON_Parse(g_last_affine_write);
	assert(fabs(fabs(cJSON_GetArrayItem(aff, 1)->valuedouble) - sin(0.7 * DEG)) < 1e-6);
	cJSON_Delete(aff);

	/* Within a gesture, a step covers the device time since the last event:
	 * 10 ms is 0.3 reference frames. It also skips the per-gesture reads:
	 * orthographic = view.affine, motion, view.extents, view.affine. */
	struct sb_event cont = move;
	cont.period = 10;
	g_rpc_count = 0;
	controller_on_spnav_event(g_ctrl, &cont);
	assert(g_rpc_count == 4);
	aff = cJSON_Parse(g_last_affine_write);
	assert(fabs(fabs(cJSON_GetArrayItem(aff, 1)->valuedouble) -
		sin(0.7 * DEG * 10.0 / REF_FRAME_MS)) < 1e-6);
	cJSON_Delete(aff);

	/* an unknown period (0) counts as a typical 16 ms event */
	cont.period = 0;
	controller_on_spnav_event(g_ctrl, &cont);
	aff = cJSON_Parse(g_last_affine_write);
	assert(fabs(fabs(cJSON_GetArrayItem(aff, 1)->valuedouble) -
		sin(0.7 * DEG * 16.0 / REF_FRAME_MS)) < 1e-6);
	cJSON_Delete(aff);

	/* ---- fly mode ---- */
	enum controller_nav_mode m = NAV_MODE_OBJECT;
	assert(controller_nav_mode_parse("fly", &m) == 0 && m == NAV_MODE_FLY);
	assert(controller_nav_mode_parse("object", &m) == 0 && m == NAV_MODE_OBJECT);
	assert(controller_nav_mode_parse("camera", &m) == -1 && m == NAV_MODE_OBJECT);
	assert(controller_nav_mode_parse(NULL, &m) == -1);
	assert(strcmp(controller_nav_mode_name(NAV_MODE_FLY), "fly") == 0);

	/* object-mode yaw, as the reference for fly's opposite direction */
	struct sb_event yaw = {0};
	yaw.type = SB_EVENT_MOTION;
	yaw.period = 1000;
	yaw.ry = 100;
	controller_on_spnav_event(g_ctrl, &yaw);
	aff = cJSON_Parse(g_last_affine_write);
	double object_yaw = cJSON_GetArrayItem(aff, 2)->valuedouble;
	assert(fabs(object_yaw) > 1e-3);
	cJSON_Delete(aff);

	controller_set_nav_mode(g_ctrl, NAV_MODE_FLY);

	/* translation and orthographic zoom are inverted relative to object mode */
	move.rz = 0;
	move.x = 100;
	move.z = 100;
	controller_on_spnav_event(g_ctrl, &move);
	aff = cJSON_Parse(g_last_affine_write);
	assert(fabs(cJSON_GetArrayItem(aff, 12)->valuedouble - pan) < 1e-5);
	assert(fabs(cJSON_GetArrayItem(aff, 14)->valuedouble + pan) < 1e-5);
	assert(fabs(g_last_extent - 9.93) < 1e-5);
	cJSON_Delete(aff);

	/* yaw turns the camera in place (position untouched), opposite to
	 * object mode's apparent direction, and keeps screen-right horizontal.
	 * Orthographic: scaled by view width / model diagonal (20 / 27.5). */
	double diag = sqrt(20.0 * 20 + 10 * 10 + 16 * 16);
	double yaw_angle = asin(fabs(object_yaw));
	controller_on_spnav_event(g_ctrl, &yaw);
	aff = cJSON_Parse(g_last_affine_write);
	double fly_yaw = cJSON_GetArrayItem(aff, 2)->valuedouble;
	assert(fly_yaw * object_yaw < 0);
	assert(fabs(fabs(fly_yaw) - sin(yaw_angle * 20.0 / diag)) < 1e-6);
	assert(fabs(cJSON_GetArrayItem(aff, 1)->valuedouble) < 1e-6);
	for(int i = 12; i < 15; i++)
		assert(fabs(cJSON_GetArrayItem(aff, i)->valuedouble) < 1e-9);
	cJSON_Delete(aff);

	/* pure roll is removed by the horizon lock: view stays unchanged */
	struct sb_event roll = {0};
	roll.type = SB_EVENT_MOTION;
	roll.period = 1000;
	roll.rz = 100;
	controller_on_spnav_event(g_ctrl, &roll);
	assert(strcmp(g_last_affine_write, "[1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1]") == 0);

	/* horizon lock off: roll goes through, scaled like any rotation
	 * (orthographic: view width / model diagonal) */
	controller_set_lock_horizon(g_ctrl, 0);
	controller_on_spnav_event(g_ctrl, &roll);
	aff = cJSON_Parse(g_last_affine_write);
	assert(fabs(fabs(cJSON_GetArrayItem(aff, 1)->valuedouble) -
		sin(0.7 * DEG * 20.0 / sqrt(20.0 * 20 + 10 * 10 + 16 * 16))) < 1e-6);
	cJSON_Delete(aff);
	controller_set_lock_horizon(g_ctrl, 1);

	/* a combined pitch+yaw+roll still ends up level */
	roll.rx = 80;
	roll.ry = -60;
	controller_on_spnav_event(g_ctrl, &roll);
	aff = cJSON_Parse(g_last_affine_write);
	assert(fabs(cJSON_GetArrayItem(aff, 1)->valuedouble) < 1e-6);
	assert(cJSON_GetArrayItem(aff, 5)->valuedouble > 0.9); /* still upright */
	cJSON_Delete(aff);

	/* Perspective: pan scales with camera-to-model distance, floored at a
	 * tenth of the model diagonal (camera sits at the model centre here),
	 * and an update inside a gesture costs only view.affine, motion,
	 * view.affine. */
	/* zoomed in 4x: orthographic fly turning 4x gentler; zoomed far out:
	 * capped at the unscaled gain */
	g_view_half = 2.5;
	controller_on_spnav_event(g_ctrl, &yaw);
	aff = cJSON_Parse(g_last_affine_write);
	assert(fabs(fabs(cJSON_GetArrayItem(aff, 2)->valuedouble) - sin(yaw_angle * 5.0 / diag)) < 1e-6);
	cJSON_Delete(aff);
	g_view_half = 1000;
	controller_on_spnav_event(g_ctrl, &yaw);
	aff = cJSON_Parse(g_last_affine_write);
	assert(fabs(fabs(cJSON_GetArrayItem(aff, 2)->valuedouble) - sin(yaw_angle)) < 1e-6);
	cJSON_Delete(aff);
	g_view_half = 10;

	/* perspective fly turning is not scaled - it turns like a real camera */
	g_perspective = 1;
	controller_on_spnav_event(g_ctrl, &yaw);
	aff = cJSON_Parse(g_last_affine_write);
	assert(fabs(fabs(cJSON_GetArrayItem(aff, 2)->valuedouble) - sin(yaw_angle)) < 1e-6);
	cJSON_Delete(aff);

	move.z = 0;
	controller_on_spnav_event(g_ctrl, &move); /* new gesture: re-reads perspective */
	aff = cJSON_Parse(g_last_affine_write);
	assert(fabs(cJSON_GetArrayItem(aff, 12)->valuedouble - 100 * PAN_GAIN * 0.35 * diag * 0.1 / 30.0) < 1e-5);
	cJSON_Delete(aff);
	cont = move;
	cont.period = 16;
	g_rpc_count = 0;
	controller_on_spnav_event(g_ctrl, &cont);
	assert(g_rpc_count == 3);
	g_perspective = 0;

	/* While the client is busy with one update, further events coalesce:
	 * the latest deflection wins, but their device time adds up, so a slow
	 * browser yields bigger steps instead of slower motion. */
	controller_set_nav_mode(g_ctrl, NAV_MODE_OBJECT);
	struct sb_event spin = {0};
	spin.type = SB_EVENT_MOTION;
	spin.period = 1000;
	spin.rz = 100;
	controller_on_spnav_event(g_ctrl, &spin); /* gesture start, full setup */
	spin.period = 10;
	g_hold = 1;
	controller_on_spnav_event(g_ctrl, &spin); /* in flight, reply withheld */
	assert(strcmp(g_held_prop, "view.affine") == 0);
	for(int i = 0; i < 3; i++)
		controller_on_spnav_event(g_ctrl, &spin); /* queued: 3 x 10 ms */
	g_write_count = 0;
	release();
	assert(g_write_count == 2); /* the in-flight update, then one coalesced */
	aff = cJSON_Parse(g_last_affine_write);
	assert(fabs(fabs(cJSON_GetArrayItem(aff, 1)->valuedouble) -
		sin(0.7 * DEG * 30.0 / REF_FRAME_MS)) < 1e-6);
	cJSON_Delete(aff);

	/* the accumulated time is capped (100 ms), so a stall isn't a jump */
	controller_on_spnav_event(g_ctrl, &spin);
	g_hold = 1;
	controller_on_spnav_event(g_ctrl, &spin);
	for(int i = 0; i < 30; i++)
		controller_on_spnav_event(g_ctrl, &spin); /* 300 ms worth */
	release();
	aff = cJSON_Parse(g_last_affine_write);
	assert(fabs(fabs(cJSON_GetArrayItem(aff, 1)->valuedouble) -
		sin(0.7 * DEG * 100.0 / REF_FRAME_MS)) < 1e-6);
	cJSON_Delete(aff);

	controller_destroy(g_ctrl);
	return 0;
}
