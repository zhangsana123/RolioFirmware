/*
 * Copyright (c) 2024 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * Runtime keymap preview: reads the active layer's bindings at draw time and
 * renders a miniature keyboard layout. Because bindings are read live via the
 * ZMK keymap API, changes made over ZMK Studio (wireless) appear on screen
 * without reflashing.
 */

#include "../../status_screen.h"
#include "../../styles.h"
#include "../../util.h"
#include "../multi_widget.h"
#include "views.h"

#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <string.h>
#include <stdio.h>

#include <zmk/keymap.h>
#include <zmk/behavior.h>

/* ========================================================================= */
/*                         LAYOUT / KEY POSITION MAP                         */
/* ========================================================================= */

/*
 * Rolio46 physical layout grouped into 4 rows of position indices.
 * Position indices come from position_map.dtsi; the order here matches the
 * physical keyboard so the preview mirrors the real key arrangement.
 */
static const uint8_t row_positions[][14] = {
	{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11},            /* row 0: 12 keys */
	{12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23},  /* row 1: 12 keys */
	{24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37}, /* row 2: 14 keys */
	{38, 39, 40, 41, 42, 43, 44, 45, 46, 47},          /* row 3: 10 keys */
};
static const uint8_t row_counts[] = {12, 12, 14, 10};

/* Key cell width per row (px). Cells are as wide as the 128px canvas allows. */
static const uint8_t row_key_w[] = {9, 9, 7, 11};
static const uint8_t row_gap = 1;
static const uint8_t row_key_h = 12;
static const uint8_t row_gap_y = 2;

/* ========================================================================= */
/*                      KEYCODE -> LABEL TRANSLATION                         */
/* ========================================================================= */

struct kc_entry {
	uint16_t usage;
	const char *label;
};

static const struct kc_entry label_table[] = {
	{0x28, "ENT"}, {0x29, "ESC"}, {0x2A, "BSP"}, {0x2B, "TAB"}, {0x2C, "SPC"},
	{0x2D, "-"},   {0x2E, "="},   {0x2F, "["},   {0x30, "]"},   {0x31, "\\"},
	{0x33, ";"},   {0x34, "'"},   {0x35, "`"},   {0x36, ","},   {0x37, "."},
	{0x38, "/"},   {0x39, "CAP"},
	{0x46, "PRT"}, {0x47, "SCL"}, {0x48, "PAU"}, {0x49, "INS"}, {0x4A, "HOM"},
	{0x4B, "PGU"}, {0x4C, "DEL"}, {0x4D, "END"}, {0x4E, "PGD"},
	{0x4F, "RGT"}, {0x50, "LFT"}, {0x51, "DWN"}, {0x52, "UP"},
	{0x54, "P/"},  {0x55, "P*"},  {0x56, "P-"},  {0x57, "P+"},  {0x58, "PE"},
	{0x59, "P1"},  {0x5A, "P2"},  {0x5B, "P3"},  {0x5C, "P4"},  {0x5D, "P5"},
	{0x5E, "P6"},  {0x5F, "P7"},  {0x60, "P8"},  {0x61, "P9"},  {0x62, "P0"},
	{0x63, "P."},
	{0xE0, "CTL"}, {0xE1, "SFT"}, {0xE2, "ALT"}, {0xE3, "GUI"},
	{0xE4, "RCT"}, {0xE5, "RSF"}, {0xE6, "RAT"}, {0xE7, "RGU"},
	{0x65, "APP"},
};

static const char *lookup_label(uint16_t usage) {
	for (size_t i = 0; i < ARRAY_SIZE(label_table); i++) {
		if (label_table[i].usage == usage) {
			return label_table[i].label;
		}
	}
	return NULL;
}

/*
 * Convert a ZMK keycode (modifiers in bits 24..31, HID usage in low 16) into a
 * short human-readable label. Single char labels get a leading uppercase letter
 * / digit directly; everything else uses the table above.
 */
static void keycode_to_label(uint32_t kc, char *buf, size_t len) {
	uint8_t mods = (kc >> 24) & 0xFF;
	uint16_t usage = kc & 0xFFFF;
	char base[8] = {0};

	if (usage >= 0x04 && usage <= 0x1D) {
		base[0] = 'A' + (usage - 0x04);
		base[1] = 0;
	} else if (usage >= 0x1E && usage <= 0x26) {
		base[0] = '1' + (usage - 0x1E);
		base[1] = 0;
	} else if (usage == 0x27) {
		base[0] = '0';
		base[1] = 0;
	} else if (usage >= 0x3A && usage <= 0x45) {
		snprintf(base, sizeof(base), "F%d", usage - 0x39);
	} else if (usage >= 0x68 && usage <= 0x73) {
		snprintf(base, sizeof(base), "F%d", usage - 0x68 + 13);
	} else {
		const char *lbl = lookup_label(usage);
		if (lbl) {
			snprintf(base, sizeof(base), "%s", lbl);
		} else {
			snprintf(base, sizeof(base), "?");
		}
	}

	if (mods) {
		char pre[5] = {0};
		int p = 0;
		if (mods & 0x01) pre[p++] = 'C';
		if (mods & 0x02) pre[p++] = 'S';
		if (mods & 0x04) pre[p++] = 'A';
		if (mods & 0x08) pre[p++] = 'G';
		snprintf(buf, len, "%s-%s", pre, base);
	} else {
		snprintf(buf, len, "%s", base);
	}
}

/* ========================================================================= */
/*                     BINDING RESOLUTION (live read)                        */
/* ========================================================================= */

/*
 * Read the binding for a position on the highest active layer. If it is
 * &trans, walk down the active layer stack to find the first non-transparent
 * binding, so the preview shows what actually fires.
 */
static const struct zmk_behavior_binding *resolve_binding(uint8_t position) {
	for (int8_t layer = zmk_keymap_highest_layer_active(); layer >= 0; layer--) {
		if (!zmk_keymap_layer_active(layer)) {
			continue;
		}
		zmk_keymap_layer_id_t id = zmk_keymap_layer_index_to_id(layer);
		const struct zmk_behavior_binding *b = zmk_keymap_get_layer_binding_at_idx(id, position);
		if (b == NULL || b->behavior_dev == NULL) {
			continue;
		}
		if (strcmp(b->behavior_dev, "trans") != 0) {
			return b;
		}
	}
	return NULL;
}

static void binding_to_label(const struct zmk_behavior_binding *b, char *buf, size_t len) {
	if (b == NULL || b->behavior_dev == NULL) {
		buf[0] = 0;
		return;
	}
	const char *dev = b->behavior_dev;

	if (strcmp(dev, "kp") == 0) {
		keycode_to_label(b->param1, buf, len);
		return;
	}
	if (strcmp(dev, "lt") == 0 || strcmp(dev, "mt") == 0) {
		/* param1 = layer, param2 = tap keycode */
		keycode_to_label(b->param2, buf, len);
		return;
	}
	if (strcmp(dev, "mo") == 0 || strcmp(dev, "to") == 0 || strcmp(dev, "tog") == 0) {
		zmk_keymap_layer_id_t id = zmk_keymap_layer_index_to_id(b->param1);
		const char *name = zmk_keymap_layer_name(id);
		if (name && name[0]) {
			snprintf(buf, len, "L%.2s", name);
		} else {
			snprintf(buf, len, "L%d", b->param1);
		}
		return;
	}

	/* Unknown / custom behavior (td1, btkp, mkp, bl, ...): show its name. */
	snprintf(buf, len, "%.3s", dev);
}

/* ========================================================================= */
/*                                RENDERING                                  */
/* ========================================================================= */

static lv_draw_label_dsc_t label_dsc;
static lv_draw_rect_dsc_t key_border_dsc;
static bool dsc_inited;

static void ensure_dsc(void) {
	if (dsc_inited) {
		return;
	}
	lv_draw_label_dsc_init(&label_dsc);
	label_dsc.font = &lv_font_montserrat_10;
	label_dsc.color = LVGL_FOREGROUND;
	label_dsc.align = LV_TEXT_ALIGN_CENTER;

	lv_draw_rect_dsc_init(&key_border_dsc);
	key_border_dsc.bg_opa = LV_OPA_TRANSP;
	key_border_dsc.border_color = LVGL_FOREGROUND;
	key_border_dsc.border_width = 1;
	key_border_dsc.radius = 1;
	dsc_inited = true;
}

static void draw_key(lv_obj_t *canvas, int x, int y, int w, const char *label) {
	ensure_dsc();
	lv_canvas_draw_rect(canvas, x, y, w, row_key_h, &key_border_dsc);
	if (label != NULL && label[0] != 0) {
		/* Vertically center the 10px glyph inside the row_key_h cell. */
		lv_canvas_draw_text(canvas, x, y + 1, w, &label_dsc, label);
	}
}

void draw_keymap_preview(lv_obj_t *canvas) {
	/* Content area: x [2, 125] (124px), y [2, 56] (54px). */
	const int area_x = 2;
	const int area_w = 124;
	const int area_y = 2;

	char label[16];
	for (uint8_t r = 0; r < 4; r++) {
		uint8_t count = row_counts[r];
		uint8_t kw = row_key_w[r];
		int row_w = count * kw + (count - 1) * row_gap;
		int x = area_x + (area_w - row_w) / 2;
		int y = area_y + r * (row_key_h + row_gap_y);
		for (uint8_t i = 0; i < count; i++) {
			const struct zmk_behavior_binding *b = resolve_binding(row_positions[r][i]);
			binding_to_label(b, label, sizeof(label));
			draw_key(canvas, x, y, kw, label[0] ? label : NULL);
			x += kw + row_gap;
		}
	}
}

/* ========================================================================= */
/*                   PERIODIC REFRESH FOR STUDIO EDITS                       */
/* ========================================================================= */

static struct k_work_delayable refresh_work;
static bool refresh_active;

static void refresh_work_handler(struct k_work *work) {
	ARG_UNUSED(work);
	if (!refresh_active) {
		return;
	}
	zmk_widget_multi_status_update_async();
	/* Reschedule for the next tick. */
	k_work_schedule(&refresh_work, K_MSEC(1000));
}

void keymap_preview_start_refresh(void) {
	if (!refresh_active) {
		refresh_active = true;
		k_work_schedule(&refresh_work, K_MSEC(1000));
	}
}

void keymap_preview_stop_refresh(void) {
	refresh_active = false;
	k_work_cancel_delayable(&refresh_work);
}

void keymap_preview_init(void) {
	k_work_init_delayable(&refresh_work, refresh_work_handler);
	refresh_active = false;
}