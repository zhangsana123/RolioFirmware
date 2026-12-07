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
#include "font5x7.h"

#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/devicetree.h>
#include <string.h>
#include <stdio.h>

#include <zmk/keymap.h>
#include <zmk/behavior.h>

/* ========================================================================= */
/*                         LAYOUT / KEY POSITION MAP                         */
/* ========================================================================= */

/*
 * Rolio46 physical layout grouped into 4 rows of position indices, split into
 * left/right halves to mirror the split keyboard. Position indices come from
 * position_map.dtsi; the order matches the physical keyboard.
 */
static const uint8_t row_positions[][14] = {
	{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11},            /* row 0: 6 + 6 */
	{12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23},  /* row 1: 6 + 6 */
	{24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37}, /* row 2: 7 + 7 */
	{38, 39, 40, 41, 42, 43, 44, 45, 46, 47},          /* row 3: 5 + 5 */
};
static const uint8_t row_left[]  = {6, 6, 7, 5};
static const uint8_t row_right[] = {6, 6, 7, 5};

/* Key cell width per row (px), tuned to fit the 128px canvas with a split gap. */
static const uint8_t row_key_w[] = {9, 9, 7, 11};
static const uint8_t key_h        = 12;   /* keycap height */
static const uint8_t intra_gap    = 1;    /* gap between adjacent keys */
static const uint8_t mid_gap      = 6;    /* gap between left/right halves */
static const uint8_t row_gap_y    = 2;    /* gap between rows */

/* ========================================================================= */
/*                      KEYCODE -> LABEL TRANSLATION                         */
/* ========================================================================= */

struct kc_entry {
	uint16_t usage;
	const char *label;
};

/*
 * Single-character labels for narrow cells. Enter (0x28), Backspace (0x2A) and
 * Shift (0xE1/E5) are rendered as pixel icons by keycode_to_label() instead of
 * appearing here. Identifiers were chosen so no two keys in the Rolio keymap
 * ever share the same glyph: Esc maps to ` (it sits where GRAVE would on the
 * base layer), Tab to T, Space to _, Caps Lock to K.
 */
static const struct kc_entry label_table[] = {
	{0x29, "`"}, {0x2B, "T"}, {0x2C, "_"},
	{0x2D, "-"},  {0x2E, "="},  {0x2F, "["},  {0x30, "]"},  {0x31, "\\"},
	{0x33, ";"},  {0x34, "'"},  {0x35, "`"},  {0x36, ","},  {0x37, "."},
	{0x38, "/"},  {0x39, "K"},
	{0x46, "P"}, {0x47, "L"}, {0x48, "p"}, {0x49, "I"}, {0x4A, "H"},
	{0x4B, "U"}, {0x4C, "D"}, {0x4D, "E"}, {0x4E, "N"},
	{0x4F, ">"},  {0x50, "<"},  {0x51, "v"},  {0x52, "^"},
	{0x54, "P/"}, {0x55, "P*"}, {0x56, "P-"}, {0x57, "P+"}, {0x58, "PE"},
	{0x59, "P1"}, {0x5A, "P2"}, {0x5B, "P3"}, {0x5C, "P4"}, {0x5D, "P5"},
	{0x5E, "P6"}, {0x5F, "P7"}, {0x60, "P8"}, {0x61, "P9"}, {0x62, "P0"},
	{0x63, "P."},
	{0xE0, "C"}, {0xE2, "A"}, {0xE3, "G"},
	{0xE4, "c"}, {0xE6, "a"}, {0xE7, "g"},
	{0x65, "AP"},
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
 * Labels may carry a control prefix in the first byte so the renderer can pick
 * a special layout instead of a plain string:
 *   0x01 LBL_FKEY_STACK  - rest of string is ASCII digit(s), drawn as "F" over
 *                          the number (option B: both fully readable in a 12px
 *                          tall cell even when the cell is only 1 char wide).
 *   0x02 LBL_ICON        - second byte is an icon id (ICON_* enum).
 * Bytes below 0x20 are never produced for normal text, so there is no clash.
 */
#define LBL_FKEY_STACK 0x01
#define LBL_ICON       0x02
enum { ICON_ENTER = 1, ICON_BACKSPACE, ICON_SHIFT };

/*
 * Convert a ZMK keycode (modifiers in bits 24..31, HID usage in low 16) into a
 * short human-readable label. Letters/digits map directly; F-keys get the
 * stacked prefix; Enter/Backspace/Shift get an icon prefix; everything else
 * uses the table above.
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
		base[0] = LBL_FKEY_STACK;
		snprintf(base + 1, sizeof(base) - 1, "%d", usage - 0x39);
	} else if (usage >= 0x68 && usage <= 0x73) {
		base[0] = LBL_FKEY_STACK;
		snprintf(base + 1, sizeof(base) - 1, "%d", usage - 0x68 + 13);
	} else if (usage == 0x28) {
		base[0] = LBL_ICON; base[1] = ICON_ENTER; base[2] = 0;
	} else if (usage == 0x2A) {
		base[0] = LBL_ICON; base[1] = ICON_BACKSPACE; base[2] = 0;
	} else if (usage == 0xE1 || usage == 0xE5) {
		base[0] = LBL_ICON; base[1] = ICON_SHIFT; base[2] = 0;
	} else {
		const char *lbl = lookup_label(usage);
		if (lbl) {
			snprintf(base, sizeof(base), "%s", lbl);
		} else {
			snprintf(base, sizeof(base), "?");
		}
	}

	/* Modifier prefixes only make sense in front of a printable label; stacked
	 * F-keys and icons carry their own layout and must not gain one. */
	if (mods && (unsigned char)base[0] >= 0x20) {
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
 * Match a behavior by comparing binding.behavior_dev against the EXACT device
 * name string the keymap stores there. ZMK stores DEVICE_DT_NAME(behavior_node)
 * in behavior_dev (see ZMK_KEYMAP_EXTRACT_BINDING), so comparing against the
 * same macro applied to the same node is guaranteed to match, regardless of
 * whether this ZMK build names behaviors by label or by node name. Behaviors
 * not present in the build resolve to NULL and are simply never matched.
 */
#define BEH_NAME(lbl)                                                               \
	COND_CODE_1(DT_NODE_HAS_STATUS(DT_NODELABEL(lbl), okay),                        \
		    (DEVICE_DT_NAME(DT_NODELABEL(lbl))), (NULL))

static const char *const beh_kp      = BEH_NAME(kp);
static const char *const beh_trans   = BEH_NAME(trans);
static const char *const beh_none    = BEH_NAME(none);
static const char *const beh_mt      = BEH_NAME(mt);
static const char *const beh_lt      = BEH_NAME(lt);
static const char *const beh_sk      = BEH_NAME(sk);
static const char *const beh_mo      = BEH_NAME(mo);
static const char *const beh_to      = BEH_NAME(to);
static const char *const beh_tog     = BEH_NAME(tog);
static const char *const beh_bl      = BEH_NAME(bl);
static const char *const beh_mkp     = BEH_NAME(mkp);
/* custom hold-tap behaviors whose tap action is &kp (param2 = tap keycode) */
static const char *const beh_btkp    = BEH_NAME(btkp);
static const char *const beh_usb_tog = BEH_NAME(usb_tog);
static const char *const beh_btclr   = BEH_NAME(btclr_kp);
static const char *const beh_mtos    = BEH_NAME(mtos);

static bool beh_eq(const char *dev, const char *name) {
	return name != NULL && dev != NULL && strcmp(dev, name) == 0;
}

/*
 * Read the binding for a position on the highest active layer. If it is
 * &trans, walk down the active layer stack to find the first non-transparent
 * binding, so the preview shows what actually fires.
 */
static const struct zmk_behavior_binding *resolve_binding(uint8_t position) {
	for (int8_t layer = zmk_keymap_highest_layer_active(); layer >= 0; layer--) {
		zmk_keymap_layer_id_t id = zmk_keymap_layer_index_to_id(layer);
		if (!zmk_keymap_layer_active(id)) {
			continue;
		}
		const struct zmk_behavior_binding *b = zmk_keymap_get_layer_binding_at_idx(id, position);
		if (b == NULL || b->behavior_dev == NULL) {
			continue;
		}
		if (!beh_eq(b->behavior_dev, beh_trans)) {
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

	if (beh_eq(dev, beh_none)) {
		buf[0] = 0;
		return;
	}
	if (beh_eq(dev, beh_kp) || beh_eq(dev, beh_sk)) {
		keycode_to_label(b->param1, buf, len);
		return;
	}
	/* Hold-tap / layer-tap / custom kp-tap: param2 is the tap keycode */
	if (beh_eq(dev, beh_mt) || beh_eq(dev, beh_lt) ||
	    beh_eq(dev, beh_btkp) || beh_eq(dev, beh_usb_tog) ||
	    beh_eq(dev, beh_btclr) || beh_eq(dev, beh_mtos)) {
		keycode_to_label(b->param2, buf, len);
		return;
	}
	/* Layer-switchers: param1 is a layer index */
	if (beh_eq(dev, beh_mo) || beh_eq(dev, beh_to) || beh_eq(dev, beh_tog)) {
		zmk_keymap_layer_id_t id = zmk_keymap_layer_index_to_id(b->param1);
		const char *name = zmk_keymap_layer_name(id);
		if (name && name[0]) {
			snprintf(buf, len, "L%.2s", name);
		} else {
			snprintf(buf, len, "L%d", (int)b->param1);
		}
		return;
	}
	if (beh_eq(dev, beh_bl)) {
		snprintf(buf, len, "BL");
		return;
	}
	if (beh_eq(dev, beh_mkp)) {
		snprintf(buf, len, "M");
		return;
	}

	/* Unknown / custom behavior (td1, scw, out, soft_off, ...): show its name. */
	snprintf(buf, len, "%.3s", dev);
}

/* ========================================================================= */
/*                                RENDERING                                  */
/* ========================================================================= */

/*
 * Text is drawn pixel-by-pixel from a built-in 5x7 monospace bitmap font so it
 * stays sharp on the 1-bit Sharp memory LCD (antialiased fonts dither into an
 * unreadable blur). Each keycap is a filled block with the label drawn in the
 * inverted colour, matching the split-keymap preview style.
 *
 * All bitmaps below are stored column-major with bit 0 = top row, the same
 * layout font5x7.h uses, so the draw loops are uniform.
 */

/* Custom key icons (5 wide x 7 tall): Enter, Backspace, Shift. */
static const uint8_t icon_bitmaps[][5] = {
	{0x08, 0x38, 0x08, 0x0E, 0x00}, /* ICON_ENTER     (carriage return arrow) */
	{0x08, 0x14, 0x22, 0x14, 0x3E}, /* ICON_BACKSPACE (left arrow + erase bar) */
	{0x04, 0x06, 0x3F, 0x06, 0x04}, /* ICON_SHIFT     (up arrow) */
};

/* Tiny 3x5 digit font used for the number under the stacked "F". */
static const uint8_t font3x5_digits[10][3] = {
	{0x0E, 0x11, 0x0E}, {0x12, 0x1F, 0x10}, {0x19, 0x15, 0x12},
	{0x11, 0x15, 0x0A}, {0x07, 0x04, 0x1F}, {0x17, 0x15, 0x09},
	{0x0E, 0x15, 0x08}, {0x19, 0x05, 0x03}, {0x0A, 0x15, 0x0A},
	{0x12, 0x15, 0x0E},
};

static void px(lv_obj_t *canvas, int x, int y, int cx, int cy, int cw, int ch,
	       lv_color_t color) {
	if (x >= cx && x < cx + cw && y >= cy && y < cy + ch) {
		lv_canvas_set_px_color(canvas, x, y, color);
	}
}

static void draw_font5x7_glyph(lv_obj_t *canvas, char c, int x, int y, int cx,
			       int cy, int cw, int ch, lv_color_t color) {
	unsigned char uc = (unsigned char)c;
	if (uc < FONT5X7_FIRST || uc >= FONT5X7_FIRST + FONT5X7_COUNT) {
		uc = '?';
	}
	int g = uc - FONT5X7_FIRST;
	for (int col = 0; col < FONT5X7_GLYPH_W; col++) {
		uint8_t bits = font5x7_data[g * FONT5X7_GLYPH_W + col];
		for (int row = 0; row < FONT5X7_GLYPH_H; row++) {
			if (!((bits >> row) & 1)) {
				continue;
			}
			px(canvas, x + col, y + row, cx, cy, cw, ch, color);
		}
	}
}

static void draw_digit3x5(lv_obj_t *canvas, int d, int x, int y, int cx, int cy,
			  int cw, int ch, lv_color_t color) {
	if (d < 0 || d > 9) {
		return;
	}
	for (int col = 0; col < 3; col++) {
		uint8_t bits = font3x5_digits[d][col];
		for (int row = 0; row < 5; row++) {
			if (!((bits >> row) & 1)) {
				continue;
			}
			px(canvas, x + col, y + row, cx, cy, cw, ch, color);
		}
	}
}

/* Stacked F-key: full-size "F" (5x7) over the number (3x5), centred in the
 * cell. Fits a 12px tall key even when the width is only one glyph. */
static void draw_stacked_fkey(lv_obj_t *canvas, int cx, int cy, int cw, int ch,
			      lv_color_t color, const char *digits) {
	int f_h = FONT5X7_GLYPH_H;
	int d_h = 5;
	int total = f_h + d_h;
	if (total > ch) {
		total = ch;
	}
	int y0 = cy + (ch - total) / 2;
	draw_font5x7_glyph(canvas, 'F', cx + (cw - FONT5X7_GLYPH_W) / 2, y0, cx, cy,
			   cw, ch, color);
	int nd = 0;
	while (digits[nd]) {
		nd++;
	}
	int dw = nd * 3 + (nd > 0 ? (nd - 1) : 0); /* 3px digit + 1px gap */
	int dx = cx + (cw - dw) / 2;
	for (int i = 0; i < nd; i++) {
		char c = digits[i];
		if (c < '0' || c > '9') {
			continue;
		}
		draw_digit3x5(canvas, c - '0', dx + i * 4, y0 + f_h, cx, cy, cw, ch,
			      color);
	}
}

static void draw_icon(lv_obj_t *canvas, int cx, int cy, int cw, int ch,
		      lv_color_t color, uint8_t id) {
	if (id < ICON_ENTER || id > ICON_SHIFT) {
		return;
	}
	const uint8_t *bmp = icon_bitmaps[id - ICON_ENTER];
	int x = cx + (cw - 5) / 2;
	int y = cy + (ch - 7) / 2;
	for (int col = 0; col < 5; col++) {
		uint8_t bits = bmp[col];
		for (int row = 0; row < 7; row++) {
			if (!((bits >> row) & 1)) {
				continue;
			}
			px(canvas, x + col, y + row, cx, cy, cw, ch, color);
		}
	}
}

static void draw_pixel_text(lv_obj_t *canvas, int cx, int cy, int cw, int ch,
			    lv_color_t color, const char *str) {
	if (str == NULL || str[0] == 0) {
		return;
	}
	unsigned char head = (unsigned char)str[0];
	if (head == LBL_FKEY_STACK) {
		draw_stacked_fkey(canvas, cx, cy, cw, ch, color, str + 1);
		return;
	}
	if (head == LBL_ICON) {
		draw_icon(canvas, cx, cy, cw, ch, color, (unsigned char)str[1]);
		return;
	}
	int len = 0;
	while (str[len]) {
		len++;
	}
	/* Only render whole glyphs that fit the cell, so a narrow key never
	 * shows a half-clipped second character. */
	int max_chars = (cw + 1) / FONT5X7_ADVANCE;
	if (max_chars < 1) {
		max_chars = 1;
	}
	if (len > max_chars) {
		len = max_chars;
	}
	int text_w = len * FONT5X7_ADVANCE - 1;
	int tx = cx + (cw - text_w) / 2;
	if (tx < cx) {
		tx = cx;
	}
	int ty = cy + (ch - FONT5X7_GLYPH_H) / 2;
	for (int ci = 0; ci < len; ci++) {
		draw_font5x7_glyph(canvas, str[ci], tx + ci * FONT5X7_ADVANCE, ty, cx,
				   cy, cw, ch, color);
	}
}

static lv_draw_rect_dsc_t keycap_dsc;
static bool dsc_inited;

static void ensure_dsc(void) {
	if (dsc_inited) {
		return;
	}
	lv_draw_rect_dsc_init(&keycap_dsc);
	/* Key block uses the foreground colour; the label inside is drawn in the
	 * background colour. Both follow the global invert option so the preview
	 * stays consistent with the rest of the status screen. */
	keycap_dsc.bg_color = LVGL_FOREGROUND;
	keycap_dsc.bg_opa = LV_OPA_COVER;
	keycap_dsc.border_width = 0;
	keycap_dsc.radius = 1;
	dsc_inited = true;
}

static void draw_key(lv_obj_t *canvas, int x, int y, int w, int h, const char *label) {
	ensure_dsc();
	lv_canvas_draw_rect(canvas, x, y, w, h, &keycap_dsc);
	draw_pixel_text(canvas, x, y, w, h, LVGL_BACKGROUND, label);
}

void draw_keymap_preview(lv_obj_t *canvas) {
	const int area_w = DISPLAY_WIDTH;
	const int total_h = 4 * key_h + 3 * row_gap_y;
	const int y_start = (MULTI_WIDGET_HEIGHT - total_h) / 2;

	char label[16];
	for (uint8_t r = 0; r < 4; r++) {
		uint8_t left_n = row_left[r];
		uint8_t right_n = row_right[r];
		uint8_t total = left_n + right_n;
		uint8_t kw = row_key_w[r];
		int row_w = total * kw + (total - 2) * intra_gap + mid_gap;
		int x = (area_w - row_w) / 2;
		int y = y_start + r * (key_h + row_gap_y);
		for (uint8_t i = 0; i < left_n; i++) {
			const struct zmk_behavior_binding *b = resolve_binding(row_positions[r][i]);
			binding_to_label(b, label, sizeof(label));
			draw_key(canvas, x, y, kw, key_h, label[0] ? label : NULL);
			x += kw + intra_gap;
		}
		x += (mid_gap - intra_gap);
		for (uint8_t i = 0; i < right_n; i++) {
			const struct zmk_behavior_binding *b = resolve_binding(row_positions[r][left_n + i]);
			binding_to_label(b, label, sizeof(label));
			draw_key(canvas, x, y, kw, key_h, label[0] ? label : NULL);
			x += kw + intra_gap;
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