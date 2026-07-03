#include "string.h"

#include "flashc.h"
#include "gpio.h"
#include "conf_board.h"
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

// step-sequencer grid: which steps (0-63, per currently-edited channel) are
// currently physically pressed, used to detect a two-step "pinch" gesture
// that defines a new loop region.
#define CHORD_SEQ_MAX_HELD 8
static u8 seq_held_steps[CHORD_SEQ_MAX_HELD];
static u8 seq_held_count;

// set right after a long-press preset SAVE completes (in ansible_grid.c's
// grid_keytimer), so the subsequent key-release event for that same press
// doesn't fall through to chord_load_preset() and re-read flash before/
// during the write actually lands -- this guards against a save-then-
// immediately-reload race that looked like "save wipes the data".
bool chord_suppress_next_preset_release;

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
static const u8 row_is_black[CHORD_KB_ROWS]  = { 0, 1, 0, 1, 0, 1 };

// returns the absolute pitch class (0-11) for a given grid column within a
// keyboard row, plus that key's octave-within-the-row (how many times the
// row has wrapped past C), and whether the key exists at all.
static bool kb_key_to_pitch(u8 row, u8 col, u8* pitch_class_out, u8* octave_out) {
	if (row >= CHORD_KB_ROWS) return false;
	// flip the keyboard vertically: row 0 (top of the grid) is now the
	// highest register, row 5 (bottom) is the lowest -- matches how a
	// piano keyboard reads when turned on its side. The black/white-key
	// cascade pattern itself (row_shift/row_is_black) is untouched, we
	// just walk it from the other end.
	row = CHORD_KB_ROWS - 1 - row;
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

	s16 base_octave = 3 + ch.octave_shift;
	s16 note = (base_octave + key_octave) * 12 + pc;
	if (note < 0) note = 0;
	if (note > 119) note = 119;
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
// degree-following (level 2): convert between an absolute note and a
// (degree, chroma_offset) pair relative to the *current* root/scale.
// degree is signed and can range across octaves (cur_scale[] covers one
// octave in 7 steps, so degree 7 = one octave above degree 0, etc).
// chroma_offset captures notes that don't land exactly on a scale degree
// (e.g. a chromatic passing tone), so the original pitch is always
// recoverable even off-scale.
// ------------------------------------------------------------

static void note_to_degree(s16 note, s8* degree_out, s8* chroma_out) {
	s16 rel = note - ch.root_note; // semitones from root, can be negative
	s16 octave = 0;
	// normalize rel into 0..11 (relative pitch class), tracking how many
	// full octaves we shifted by so degree can be re-expanded later
	while (rel < 0) { rel += 12; octave--; }
	while (rel >= 12) { rel -= 12; octave++; }

	// find the closest scale degree (by absolute semitone distance) to
	// this relative pitch class; ties favor the lower degree
	u8 best_i = 0;
	s8 best_diff = 127;
	for (u8 i = 0; i < 7; i++) {
		s8 diff = (s8)rel - (s8)(cur_scale[i] % 12);
		if (diff < 0) diff = -diff;
		if (diff < best_diff) {
			best_diff = diff;
			best_i = i;
		}
	}

	s8 chroma = (s8)rel - (s8)(cur_scale[best_i] % 12);
	// keep chroma in a small +-6 range by wrapping to the nearer octave
	// equivalent if the raw distance the long way around is smaller
	if (chroma > 6) chroma -= 12;
	if (chroma < -6) chroma += 12;

	*degree_out = (s8)(best_i + 7 * octave);
	*chroma_out = chroma;
}

static s16 degree_to_note(s8 degree, s8 chroma) {
	// degree can be negative or >6; split back into octave + 0-6 index
	s16 idx = degree % 7;
	s16 oct = degree / 7;
	if (idx < 0) { idx += 7; oct -= 1; }

	s16 note = ch.root_note + cur_scale[idx] + 12 * oct + chroma;
	if (note < 0) note = 0;
	if (note > 119) note = 119;
	return note;
}

// ------------------------------------------------------------
// output routing
// ------------------------------------------------------------

static void chord_output_note_on(u8 voice, s16 note) {
	if (voice >= CHORD_NUM_VOICES) return;

	// CV1-4/TR1-4 only. Just Friends, ER-301, etc. are driven entirely
	// through ansible's own [follower] setup screen (the same path Kria
	// uses) so set_cv_note/set_tr's built-in follower fan-out handles
	// them -- chord no longer talks i2c directly, avoiding any conflict
	// with the follower subsystem's own JF_MODE/init management.
	set_cv_note(voice, (u16)note, 0);
	set_tr(TR1 + voice);
}

static void chord_output_note_off(u8 voice) {
	if (voice >= CHORD_NUM_VOICES) return;

	clr_tr(TR1 + voice);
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
		// NOTE: deliberately does NOT touch ansible's [follower] octave
		// offset. That offset is applied uniformly to every CV1-4 note,
		// keyboard and sequencer alike -- syncing it here would re-shift
		// already-recorded sequence steps every time OCTAVE changes,
		// breaking degree-following (root-only transposition). Keyboard
		// register vs. actual pitch may drift slightly; the sequencer's
		// integrity is prioritized over that cosmetic match.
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

	case CHORD_CAT_SEQ:
		if (content_col < CHORD_SEQ_CHANNELS) {
			ch.seq_edit_channel = content_col;
		}
		break;

	case CHORD_CAT_SEQDIV:
		// content row shows divide values 1-8 across cols 0-7;
		// seq_clock_div is stored as (divide-1), i.e. 0 = every clock.
		if (content_col < 8) {
			ch.seq_clock_div[ch.seq_edit_channel] = content_col;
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

	for (u8 c = 0; c < CHORD_SEQ_CHANNELS; c++) {
		d->seq_loop_start[c] = 0;
		d->seq_loop_end[c] = CHORD_SEQ_STEPS - 1; // full 64-step range by default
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
	// explicit memcpy instead of a plain struct assignment -- chord_data_t
	// is large and contains multi-dimensional arrays (the 4x64 sequencer
	// data), so this avoids relying on the compiler's generated copy code
	// for a struct this size/shape being correct in every case.
	memcpy(&ch, (const void*)&f.chord_state.ch[preset], sizeof(ch));
	calc_scale(ch.scale);
	memset(voice_active, 0, sizeof(voice_active));
	held_count = 0;
}
static void chord_load_preset(void) {
	flashc_memset8((void*)&(f.chord_state.preset), preset, 1, true);
	init_chord();
	resume_chord();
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
	u8 x, y, z;
	monome_grid_key_parse_event_data(data, &x, &y, &z);

	if (preset_mode) {
		preset_mode_handle_key(x, y, z, ch.glyph);

		// track this press in the shared held_keys/key_times arrays so
		// grid_keytimer() (in ansible_grid.c) can detect a long-press on
		// col 0 and trigger the SAVE branch for mGridChord. Without this,
		// Chord never registers a hold at all -- the timer simply never
		// fires for it, which made every long-press behave like nothing
		// had been saved.
		u8 index = y * 16 + x;
		if (z) {
			if (key_count < MAX_HELD_KEYS) {
				held_keys[key_count] = index;
				key_count++;
				key_times[index] = GRID_KEY_HOLD_TIME;
			}
		} else {
			u8 found = 0;
			for (u8 i1 = 0; i1 < key_count; i1++) {
				if (held_keys[i1] == index) found++;
				if (found) held_keys[i1] = held_keys[i1 + 1];
			}
			if (key_count > 0) key_count--;
		}

		if (z == 0) {
			if (chord_suppress_next_preset_release) {
				// this release belongs to the long-press that just
				// finished SAVING; skip the reload so we don't read
				// flash back before/while the write actually lands.
				chord_suppress_next_preset_release = false;
			} else {
				bool fsel = follower_select;
				if (x == 0 && fsel == false) {
					preset = y;
					chord_load_preset();
				}
			}
		}
		monomeFrameDirty++;
		return;
	}

	// settings rows only live in the keyboard half (cols 0-7); cols 8-15
	// on these same rows belong entirely to the step sequencer below.
	if (y == CHORD_ROW_CATEGORY && x < CHORD_KB_COLS) {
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

	if (ch.held_category != CHORD_CAT_NONE && y == CHORD_ROW_CONTENT && x < CHORD_KB_COLS) {
		if (z == 1) {
			chord_apply_category(ch.held_category, x);
			monomeFrameDirty++;
		}
		return;
	}

	if (y < CHORD_KB_ROWS && x < CHORD_KB_COLS) {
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

	// cols 8-15, rows 0-7: step sequencer for the currently edited channel
	if (y < CHORD_SEQ_ROWS && x >= CHORD_KB_COLS) {
		u8 sx = x - CHORD_KB_COLS;
		u8 step_idx = y * CHORD_SEQ_COLS + sx;

		if (z == 1) {
			// track this step as physically held
			if (seq_held_count < CHORD_SEQ_MAX_HELD) {
				seq_held_steps[seq_held_count++] = step_idx;
			}

			// two-step pinch: as soon as a second step is held at the same
			// time, the lower-numbered one becomes the loop start and the
			// higher-numbered one the loop end (regardless of press order).
			if (seq_held_count == 2) {
				u8 a = seq_held_steps[0];
				u8 b = seq_held_steps[1];
				u8 lo = (a < b) ? a : b;
				u8 hi = (a < b) ? b : a;
				ch.seq_loop_start[ch.seq_edit_channel] = lo;
				ch.seq_loop_end[ch.seq_edit_channel] = hi;
				ch.seq_playhead[ch.seq_edit_channel] = lo;
			} else if (seq_held_count == 1) {
				u8 chan = ch.seq_edit_channel;

				bool kb_held = false;
				if (ch.poly_mode == chPolyMono) {
					kb_held = (held_count > 0);
				} else {
					for (u8 v = 0; v < CHORD_NUM_VOICES; v++) {
						if (voice_active[v]) { kb_held = true; break; }
					}
				}

				if (kb_held) {
					s16 note = -1;
					if (ch.poly_mode == chPolyMono) {
						if (held_count > 0) {
							u8 last = held_stack[held_count - 1];
							note = kb_key_to_note(last / CHORD_GRID_COLS, last % CHORD_GRID_COLS);
						}
					} else {
						for (u8 v = 0; v < CHORD_NUM_VOICES; v++) {
							if (voice_active[v]) { note = voice_semitone[v]; break; }
						}
					}
					if (note >= 0) {
						// degree-following (level 2): store as (degree, chroma)
						// relative to the root/scale active right now, so both
						// root transposition and scale changes carry this
						// step's musical role along.
						s8 degree, chroma;
						note_to_degree(note, &degree, &chroma);
						ch.seq_degree[chan][step_idx] = degree;
						ch.seq_chroma[chan][step_idx] = chroma;
						ch.seq_active[chan][step_idx] = 1;
					}
				} else {
					ch.seq_active[chan][step_idx] = !ch.seq_active[chan][step_idx];
				}
			}
			monomeFrameDirty++;
		} else {
			// key released: remove it from the held list
			for (u8 i = 0; i < seq_held_count; i++) {
				if (seq_held_steps[i] == step_idx) {
					for (u8 j = i; j < seq_held_count - 1; j++) {
						seq_held_steps[j] = seq_held_steps[j + 1];
					}
					seq_held_count--;
					break;
				}
			}
		}
	}
}

// ------------------------------------------------------------
// LED refresh
// ------------------------------------------------------------

void refresh_chord(void) {
	memset(monomeLedBuffer, 0, MONOME_MAX_LED_BYTES);

	// rows 0-5: chromatic keyboard (left half only, cols 0-7)
	for (u8 y = 0; y < CHORD_KB_ROWS; y++) {
		for (u8 x = 0; x < CHORD_KB_COLS; x++) {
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
				level = 10;
			} else if (in_scale) {
				level = 5; // mid brightness: in-scale, non-root
			} else {
				level = 1; // out of scale, black or white key alike
			}
			monomeLedBuffer[y * CHORD_GRID_COLS + x] = level;
		}
	}

	// row 6: category buttons (cols 0-5 used, 6-15 empty)
	static const u8 cat_count = 8;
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

		case CHORD_CAT_SEQ:
			for (u8 i = 0; i < CHORD_SEQ_CHANNELS; i++) {
				row[i] = (i == ch.seq_edit_channel) ? L2 : L1;
			}
			break;

		case CHORD_CAT_SEQDIV:
			for (u8 i = 0; i < 8; i++) {
				row[i] = (i == ch.seq_clock_div[ch.seq_edit_channel]) ? L2 : L1;
			}
			break;

		default:
			break;
		}
	}

	// cols 8-15, rows 0-7: 64-step sequencer for the currently selected channel
	{
		u8 chan = ch.seq_edit_channel;
		u8 loop_start = ch.seq_loop_start[chan];
		u8 loop_end = ch.seq_loop_end[chan];

		for (u8 sy = 0; sy < CHORD_SEQ_ROWS; sy++) {
			for (u8 sx = 0; sx < CHORD_SEQ_COLS; sx++) {
				u8 step_idx = sy * CHORD_SEQ_COLS + sx;
				bool active = ch.seq_active[chan][step_idx] != 0;
				bool is_playhead = (step_idx == ch.seq_playhead[chan]);
				bool in_loop = (step_idx >= loop_start && step_idx <= loop_end);

				u8 level;
				if (is_playhead) {
					level = L2;
				} else if (active) {
					level = in_loop ? L1 : 3; // dim if outside the loop region
				} else {
					level = 0; // off step: fully dark
				}
				monomeLedBuffer[sy * CHORD_GRID_COLS + (CHORD_KB_COLS + sx)] = level;
			}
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

// advance one channel's sequence by one step and (if active and the
// keyboard isn't already using that channel's voice) fire its CV/gate.
// channel n always maps to CV(n+1)/TR(n+1) -- fixed 1:1 with chord's own
// keyboard voices, so keyboard playing on that voice always wins.
static void chord_seq_advance_channel(u8 chan) {
	if (chan >= CHORD_SEQ_CHANNELS) return;

	u8 loop_start = ch.seq_loop_start[chan];
	u8 loop_end = ch.seq_loop_end[chan];
	if (loop_end >= CHORD_SEQ_STEPS) loop_end = CHORD_SEQ_STEPS - 1;
	if (loop_start > loop_end) loop_start = loop_end; // defensive: never invert

	if (ch.seq_playhead[chan] >= loop_end || ch.seq_playhead[chan] < loop_start) {
		ch.seq_playhead[chan] = loop_start;
	} else {
		ch.seq_playhead[chan] = ch.seq_playhead[chan] + 1;
	}
	u8 step_idx = ch.seq_playhead[chan];

	bool kb_using_voice = voice_active[chan];
	if (kb_using_voice) return; // keyboard has priority on this CV/TR pair

	if (ch.seq_active[chan][step_idx]) {
		// degree-following (level 2): re-derive the note from the stored
		// (degree, chroma) pair using the root/scale active right now,
		// so both root transposition and full scale changes carry this
		// step's musical role along with them.
		s8 degree = ch.seq_degree[chan][step_idx];
		s8 chroma = ch.seq_chroma[chan][step_idx];
		s16 note = degree_to_note(degree, chroma);
		set_cv_note(chan, (u16)note, 0);
		set_tr(TR1 + chan);
	} else {
		clr_tr(TR1 + chan);
	}
}

// per-channel clock multiply/divide counters
static u8 seq_clock_count[CHORD_SEQ_CHANNELS];

static void chord_seq_clock_tick(void) {
	for (u8 c = 0; c < CHORD_SEQ_CHANNELS; c++) {
		u8 div = ch.seq_clock_div[c];
		// seq_clock_div: 0 = every clock (1x), N>0 = every (N+1) clocks
		// (multiply support can extend this later; division covers the
		// common "run this channel at half/quarter speed" case for now)
		seq_clock_count[c]++;
		if (seq_clock_count[c] > div) {
			seq_clock_count[c] = 0;
			chord_seq_advance_channel(c);
		}
	}
	monomeFrameDirty++;
}

static void chord_seq_reset(void) {
	for (u8 c = 0; c < CHORD_SEQ_CHANNELS; c++) {
		ch.seq_playhead[c] = CHORD_SEQ_STEPS - 1; // so next tick lands on step 0
		seq_clock_count[c] = 0;
	}
	monomeFrameDirty++;
}

void handler_ChordTr(s32 data) {
	switch (data) {
	case 1: // clock-in jack, rising edge
		chord_seq_clock_tick();
		break;
	case 3: // tr-in jack, rising edge -- reset all channels to step 0
		chord_seq_reset();
		break;
	default:
		break;
	}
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
	default:
		break;
	}
}
