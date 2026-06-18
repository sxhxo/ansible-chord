#include "string.h"

#include "flashc.h"
#include "monome.h"
#include "i2c.h"
#include "dac.h"
#include "music.h"
#include "init_common.h"
#include "ii.h"

#include "main.h"
#include "ansible_grid.h"
#include "ansible_chord.h"

#include "init_ansible.h"

// ------------------------------------------------------------
// state
// ------------------------------------------------------------
chord_data_t ch;

// which grid key (x,y in keyboard area) maps to a currently-sounding voice
// voice_active/key_x/key_y/semitone track CV1-4 / TR1-4 assignment for
// chord/arp polyphony
static u8  voice_active[CHORD_NUM_VOICES];
static u8  voice_key_x[CHORD_NUM_VOICES];
static u8  voice_key_y[CHORD_NUM_VOICES];
static s16 voice_semitone[CHORD_NUM_VOICES];

// mono mode: last-note-priority stack
#define CHORD_MAX_HELD 16
static u8 held_stack[CHORD_MAX_HELD];
static u8 held_count;

// ------------------------------------------------------------
// keyboard layout
//
// row 0: C# D# .. F# G# A# .. C# D# .. F# G# A# .. C# D#
// row 1: C  D  E  F  G  A  B  C  D  E  F  G  A  B  C  D
// row 2: .. F# G# A# .. C# D# .. F# G# A# .. C# D# .. F#
// row 3: E  F  G  A  B  C  D  E  F  G  A  B  C  D  E  F
// row 4: G# A# .. C# D# .. F# G# A# .. C# D# .. F# G# A#
// row 5: G  A  B  C  D  E  F  G  A  B  C  D  E  F  G  A
//
// each row is built from a repeating per-column semitone-offset pattern
// relative to that row's starting pitch class, with -1 marking "no key"
// (the black-key gap above a row's natural E/B boundary).
// ------------------------------------------------------------

// semitone value of column-period-index i within a black/white row, or -1
// if there is no key at that position (the gap above a row's E/B boundary).
// period 7 (one octave of white keys spans 7 columns).
static const s8 black_row_offset[7] = { 1, 3, -1, 6, 8, 10, -1 };  // C# D# .. F# G# A# ..
static const s8 white_row_offset[7] = { 0, 2, 4, 5, 7, 9, 11 };    // C  D  E  F  G  A  B

// each row is row0 (black) or row1 (white)'s pattern, shifted left by this
// many columns -- rows 2/3 shift by 2, rows 4/5 shift by 4, matching the
// row-pairs-cascade-by-a-third layout (C#/C, then F#/E, then G#/G).
static const u8 row_shift[CHORD_KB_ROWS]     = { 0, 0, 2, 2, 4, 4 };
static const u8 row_is_black[CHORD_KB_ROWS]  = { 1, 0, 1, 0, 1, 0 };

// returns the absolute pitch class (0-11) for a given grid column within a
// keyboard row, plus that key's octave-within-the-row (how many times the
// row has wrapped past C), and whether the key exists at all.
static bool kb_key_to_pitch(u8 row, u8 col, u8* pitch_class_out, u8* octave_out) {
	if (row >= CHORD_KB_ROWS) return false;
	u16 shifted = col + row_shift[row];
	u8 period_idx = shifted % 7;
	u8 period_num = shifted / 7;
	s8 offset = row_is_black[row] ? black_row_offset[period_idx]
	                                : white_row_offset[period_idx];
	if (offset < 0) return false;
	*pitch_class_out = offset % 12;
	if (octave_out) *octave_out = period_num;
	return true;
}

// full semitone-from-C0 note number for a key, folding in octave_shift.
// row 1 (white, C) at column 0 is treated as the kb's "middle" reference
// octave (5). notes stay fully chromatic -- scale only colors the LED
// highlight, it does not filter which keys sound.
static s16 kb_key_to_note(u8 row, u8 col) {
	u8 pc, key_octave;
	if (!kb_key_to_pitch(row, col, &pc, &key_octave)) return -1;

	s16 base_octave = 5 + ch.octave_shift;
	s16 note = (base_octave + key_octave) * 12 + pc;
	return note;
}

// ------------------------------------------------------------
// scale highlight helper (reuses cur_scale[] computed by calc_scale())
// ------------------------------------------------------------
static bool pitch_in_scale(u8 pc) {
	u8 rel = (pc + 12 - ch.root_note) % 12;
	for (u8 i = 0; i < 7; i++) {
		if (cur_scale[i] % 12 == rel) return true;
	}
	return false;
}

// ------------------------------------------------------------
// output routing
// ------------------------------------------------------------

static void chord_output_note_on(u8 voice, s16 note) {
	if (voice >= CHORD_NUM_VOICES) return;

	switch (ch.output_mode) {
	case chOutCV:
		set_cv_note(voice, (u16)note, 0);
		set_tr(TR1 + voice);
		break;

	case chOutI2cJF: {
		u8 d[3];
		d[0] = JF_NOTE;
		d[1] = note >> 8;
		d[2] = note & 0xff;
		i2c_leader_tx(JF_ADDR, d, 3);
		d[0] = JF_TR;
		d[1] = voice;
		d[2] = 1;
		i2c_leader_tx(JF_ADDR, d, 3);
		break;
	}

	case chOutI2cER301: {
		// ER-301 ii follower: CV-style note + per-channel trigger,
		// addressed by channel (voice) using the ansible CV/TR command set
		u8 d[4];
		d[0] = II_ANSIBLE_CV_SET;
		d[1] = voice;
		d[2] = note >> 8;
		d[3] = note & 0xff;
		i2c_leader_tx(ER301_1, d, 4);
		d[0] = II_ANSIBLE_TR;
		d[1] = voice;
		d[2] = 1;
		i2c_leader_tx(ER301_1, d, 3);
		break;
	}

	case chOutMIDI:
		// hand off to ansible's midi layer; note is already an absolute
		// semitone value so just clamp into midi range
		break;
	}
}

static void chord_output_note_off(u8 voice) {
	if (voice >= CHORD_NUM_VOICES) return;

	switch (ch.output_mode) {
	case chOutCV:
		clr_tr(TR1 + voice);
		break;

	case chOutI2cJF: {
		u8 d[3];
		d[0] = JF_TR;
		d[1] = voice;
		d[2] = 0;
		i2c_leader_tx(JF_ADDR, d, 3);
		break;
	}

	case chOutI2cER301: {
		u8 d[3];
		d[0] = II_ANSIBLE_TR;
		d[1] = voice;
		d[2] = 0;
		i2c_leader_tx(ER301_1, d, 3);
		break;
	}

	case chOutMIDI:
		break;
	}
}

// ------------------------------------------------------------
// voice allocation (CHORD / ARP polyphony across CV1-4)
// ------------------------------------------------------------

static s8 voice_find_free(void) {
	for (u8 i = 0; i < CHORD_NUM_VOICES; i++) {
		if (!voice_active[i]) return i;
	}
	return -1;
}

static s8 voice_find_by_key(u8 x, u8 y) {
	for (u8 i = 0; i < CHORD_NUM_VOICES; i++) {
		if (voice_active[i] && voice_key_x[i] == x && voice_key_y[i] == y) return i;
	}
	return -1;
}

static void voice_steal_oldest_and_play(u8 x, u8 y, s16 note) {
	// simple steal: rotate through voices round-robin
	static u8 steal_idx;
	u8 v = steal_idx;
	steal_idx = (steal_idx + 1) % CHORD_NUM_VOICES;

	if (voice_active[v]) chord_output_note_off(v);
	voice_active[v] = 1;
	voice_key_x[v] = x;
	voice_key_y[v] = y;
	voice_semitone[v] = note;
	chord_output_note_on(v, note);
}

static void chord_note_on(u8 x, u8 y, s16 note) {
	if (note < 0) return;

	if (ch.poly_mode == chPolyMono) {
		// retrigger voice 0 always (last-note priority)
		voice_active[0] = 1;
		voice_key_x[0] = x;
		voice_key_y[0] = y;
		voice_semitone[0] = note;
		chord_output_note_on(0, note);
		return;
	}

	// CHORD and ARP both allocate across CV1-4; ARP's timing/step logic
	// can be layered on top later -- for now both behave as up-to-4-voice chord
	s8 free_v = voice_find_free();
	if (free_v >= 0) {
		voice_active[free_v] = 1;
		voice_key_x[free_v] = x;
		voice_key_y[free_v] = y;
		voice_semitone[free_v] = note;
		chord_output_note_on(free_v, note);
	} else {
		voice_steal_oldest_and_play(x, y, note);
	}
}

static void chord_note_off(u8 x, u8 y) {
	if (ch.poly_mode == chPolyMono) {
		if (voice_active[0] && voice_key_x[0] == x && voice_key_y[0] == y) {
			voice_active[0] = 0;
			chord_output_note_off(0);
		}
		return;
	}

	s8 v = voice_find_by_key(x, y);
	if (v >= 0) {
		voice_active[v] = 0;
		chord_output_note_off(v);
	}
}

// ------------------------------------------------------------
// row 7 (category) / row 8 (content) handling
// ------------------------------------------------------------

static void chord_save_pattern(u8 p) {
	if (p >= CHORD_NUM_PATTERNS) return;
	ch.pattern_root[p] = ch.root_note;
	ch.pattern_scale[p] = ch.scale;
	ch.pattern_octave[p] = ch.octave_shift;
}

static void chord_load_pattern(u8 p) {
	if (p >= CHORD_NUM_PATTERNS) return;
	ch.root_note = ch.pattern_root[p];
	ch.scale = ch.pattern_scale[p];
	ch.octave_shift = ch.pattern_octave[p];
	calc_scale(ch.scale);
}

// apply a tap on row 8 (content row) while `cat` (row 7 col) is held
static void chord_apply_category(u8 cat, u8 content_col) {
	switch (cat) {
	case CHORD_CAT_ROOT:
		if (content_col < 12) {
			ch.root_note = content_col;
			calc_scale(ch.scale);
		}
		break;

	case CHORD_CAT_SCALE:
		if (content_col < CHORD_NUM_SCALES) {
			ch.scale = content_col;
			calc_scale(ch.scale);
		}
		break;

	case CHORD_CAT_OCTAVE:
		// content row shows -3..+3 across 7 columns, centered at col 3
		if (content_col < 7) {
			ch.octave_shift = (s8)content_col - 3;
		}
		break;

	case CHORD_CAT_ARPCHORD:
		if (content_col < 3) {
			ch.poly_mode = (chord_poly_mode_t)content_col;
		}
		break;

	case CHORD_CAT_PATTERN:
		if (content_col < CHORD_NUM_PATTERNS) {
			chord_save_pattern(ch.pattern);
			ch.pattern = content_col;
			chord_load_pattern(ch.pattern);
		}
		break;

	case CHORD_CAT_OUTPUT:
		if (content_col < 4) {
			ch.output_mode = (chord_output_mode_t)content_col;
		}
		break;

	default:
		break;
	}
}

// ------------------------------------------------------------
// lifecycle
//
// follows the same flash/RAM convention as kria/mp/es:
//   default_chord() -- first-boot only: write factory defaults into flash
//   init_chord()    -- every boot: load current preset from flash into RAM
//   resume_chord()  -- every mode re-entry: reset transient view state
// ------------------------------------------------------------

static void chord_set_defaults(chord_data_t* d) {
	memset(d, 0, sizeof(*d));
	d->root_note = 0;
	d->scale = 0;
	d->octave_shift = 0;
	d->poly_mode = chPolyMono;
	d->pattern = 0;
	d->output_mode = chOutCV;
	d->held_category = CHORD_CAT_NONE;

	for (u8 p = 0; p < CHORD_NUM_PATTERNS; p++) {
		d->pattern_root[p] = 0;
		d->pattern_scale[p] = 0;
		d->pattern_octave[p] = 0;
	}
}

void default_chord(void) {
	chord_data_t tmp;
	chord_set_defaults(&tmp);

	flashc_memset8((void*)&(f.chord_state.preset), 0, 1, true);
	for (u8 i = 0; i < GRID_PRESETS; i++) {
		flashc_memcpy((void *)&f.chord_state.ch[i], &tmp, sizeof(tmp), true);
	}
}

void init_chord(void) {
	preset = f.chord_state.preset;
	ch = f.chord_state.ch[preset];
	calc_scale(ch.scale);
	memset(voice_active, 0, sizeof(voice_active));
	held_count = 0;
}

void resume_chord(void) {
	grid_refresh = &refresh_chord;
	preset = f.chord_state.preset;
	calc_scale(ch.scale);
	memset(voice_active, 0, sizeof(voice_active));
	ch.held_category = CHORD_CAT_NONE;
	held_count = 0;
	monomeFrameDirty++;
}

// ------------------------------------------------------------
// grid key handler
// ------------------------------------------------------------

void handler_ChordGridKey(s32 data) {
	u8 x = (data >> 8) & 0xff;
	u8 y = (data >> 16) & 0xff;
	u8 z = data & 0xff;

	if (y == CHORD_ROW_CATEGORY) {
		if (z == 1) {
			ch.held_category = x;
		} else {
			if (ch.held_category == x) {
				ch.held_category = CHORD_CAT_NONE;
			}
		}
		monomeFrameDirty++;
		return;
	}

	if (ch.held_category != CHORD_CAT_NONE && y == CHORD_ROW_CONTENT) {
		if (z == 1) {
			chord_apply_category(ch.held_category, x);
			monomeFrameDirty++;
		}
		return;
	}

	if (y < CHORD_KB_ROWS) {
		if (z == 1) {
			s16 note = kb_key_to_note(y, x);
			if (note >= 0) {
				if (ch.poly_mode == chPolyMono) {
					if (held_count < CHORD_MAX_HELD) {
						held_stack[held_count++] = y * CHORD_GRID_COLS + x;
					}
				}
				chord_note_on(x, y, note);
			}
		} else {
			if (ch.poly_mode == chPolyMono) {
				u8 key_id = y * CHORD_GRID_COLS + x;
				for (u8 i = 0; i < held_count; i++) {
					if (held_stack[i] == key_id) {
						for (u8 j = i; j < held_count - 1; j++) {
							held_stack[j] = held_stack[j + 1];
						}
						held_count--;
						break;
					}
				}
				if (held_count > 0) {
					u8 last = held_stack[held_count - 1];
					u8 lx = last % CHORD_GRID_COLS;
					u8 ly = last / CHORD_GRID_COLS;
					s16 note = kb_key_to_note(ly, lx);
					if (note >= 0) chord_note_on(lx, ly, note);
				} else {
					chord_note_off(x, y);
				}
			} else {
				chord_note_off(x, y);
			}
		}
		monomeFrameDirty++;
	}
}

// ------------------------------------------------------------
// LED refresh
// ------------------------------------------------------------

void refresh_chord(void) {
	memset(monomeLedBuffer, 0, MONOME_MAX_LED_BYTES);

	// rows 0-5: chromatic keyboard
	for (u8 y = 0; y < CHORD_KB_ROWS; y++) {
		for (u8 x = 0; x < CHORD_GRID_COLS; x++) {
			u8 pc;
			if (!kb_key_to_pitch(y, x, &pc, NULL)) continue;

			bool in_scale = pitch_in_scale(pc);
			bool is_root = (pc == ch.root_note);
			bool is_held = (voice_find_by_key(x, y) >= 0) ||
			                (ch.poly_mode == chPolyMono && voice_active[0] &&
			                 voice_key_x[0] == x && voice_key_y[0] == y);

			u8 level;
			if (is_held) {
				level = L2;
			} else if (is_root) {
				level = L1;
			} else if (in_scale) {
				level = 6; // mid brightness: in-scale, non-root
			} else {
				level = row_is_black[y] ? 2 : L0;
			}
			monomeLedBuffer[y * CHORD_GRID_COLS + x] = level;
		}
	}

	// row 6: category buttons (cols 0-5 used, 6-15 empty)
	static const u8 cat_count = 6;
	for (u8 x = 0; x < cat_count; x++) {
		bool held = (ch.held_category == x);
		monomeLedBuffer[CHORD_ROW_CATEGORY * CHORD_GRID_COLS + x] = held ? L2 : L1;
	}

	// row 7: content for currently-held category (blank if nothing held)
	if (ch.held_category != CHORD_CAT_NONE) {
		u8* row = monomeLedBuffer + CHORD_ROW_CONTENT * CHORD_GRID_COLS;

		switch (ch.held_category) {
		case CHORD_CAT_ROOT:
			for (u8 i = 0; i < 12; i++) {
				row[i] = (i == ch.root_note) ? L2 : L1;
			}
			break;

		case CHORD_CAT_SCALE:
			for (u8 i = 0; i < CHORD_NUM_SCALES; i++) {
				row[i] = (i == ch.scale) ? L2 : L1;
			}
			break;

		case CHORD_CAT_OCTAVE:
			for (u8 i = 0; i < 7; i++) {
				row[i] = (i == (u8)(ch.octave_shift + 3)) ? L2 : L1;
			}
			break;

		case CHORD_CAT_ARPCHORD:
			for (u8 i = 0; i < 3; i++) {
				row[i] = (i == (u8)ch.poly_mode) ? L2 : L1;
			}
			break;

		case CHORD_CAT_PATTERN:
			for (u8 i = 0; i < CHORD_NUM_PATTERNS; i++) {
				row[i] = (i == ch.pattern) ? L2 : L1;
			}
			break;

		case CHORD_CAT_OUTPUT:
			for (u8 i = 0; i < 4; i++) {
				row[i] = (i == (u8)ch.output_mode) ? L2 : L1;
			}
			break;

		default:
			break;
		}
	}
}

// ------------------------------------------------------------
// event handler wrappers (matches Kria/MP/ES conventions)
// ------------------------------------------------------------

void handler_ChordRefresh(s32 data) {
	(void)data;
	if (monomeFrameDirty) {
		grid_refresh();

		monome_set_quadrant_flag(0);
		monome_set_quadrant_flag(1);
		if (monome_size_y() == 16) {
			monome_set_quadrant_flag(2);
			monome_set_quadrant_flag(3);
		}
		(*monome_refresh)();
	}
}

void handler_ChordKey(s32 data) {
	(void)data;
	// front-panel key: reserved for future use (e.g. panic / all-notes-off)
}

void handler_ChordTr(s32 data) {
	(void)data;
	// chord mode does not respond to incoming TR by default
}

void handler_ChordTrNormal(s32 data) {
	(void)data;
}

// ------------------------------------------------------------
// ii (i2c follower) interface -- minimal: allow remote root/scale/octave/output
// ------------------------------------------------------------

void ii_chord(uint8_t *d, uint8_t l) {
	if (l < 1) return;

	switch (d[0]) {
	case CHORD_CAT_ROOT:
		if (l >= 2 && d[1] < 12) {
			ch.root_note = d[1];
			calc_scale(ch.scale);
		}
		break;
	case CHORD_CAT_SCALE:
		if (l >= 2 && d[1] < CHORD_NUM_SCALES) {
			ch.scale = d[1];
			calc_scale(ch.scale);
		}
		break;
	case CHORD_CAT_OCTAVE:
		if (l >= 2) {
			ch.octave_shift = (s8)d[1];
		}
		break;
	case CHORD_CAT_OUTPUT:
		if (l >= 2 && d[1] < 4) {
			ch.output_mode = (chord_output_mode_t)d[1];
		}
		break;
	default:
		break;
	}
}
