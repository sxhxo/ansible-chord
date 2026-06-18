#pragma once

#include "ansible_grid.h"

// ============================================================
// CHORD MODE — chromatic keyboard grid mode for Ansible
// 16x8 grid layout:
//   rows 0-5 : chromatic keyboard (6 octaves)
//   row 6    : settings category select (hold)
//   row 7    : category content (shown while row 6 held)
// ============================================================

#define CHORD_NUM_VOICES   4   // CV1-4 / TR1-4 max polyphony
#define CHORD_NUM_PATTERNS 8
#define CHORD_NUM_SCALES   7   // reuse SCALE_INT modes (ionian..locrian)
#define CHORD_KB_ROWS      6
#define CHORD_GRID_COLS    16

#define CHORD_ROW_CATEGORY 6   // row 7 in 1-indexed UI language
#define CHORD_ROW_CONTENT  7   // row 8 in 1-indexed UI language

#define CHORD_CAT_ROOT     0
#define CHORD_CAT_SCALE    1
#define CHORD_CAT_OCTAVE   2
#define CHORD_CAT_ARPCHORD 3
#define CHORD_CAT_PATTERN  4
#define CHORD_CAT_OUTPUT   5
#define CHORD_CAT_NONE     255

typedef enum {
	chPolyMono = 0,  // single voice, last note priority
	chPolyChord = 1, // up to CHORD_NUM_VOICES held notes -> CV1-4
	chPolyArp = 2,   // held notes arpeggiated across CV1-4 in sequence
} chord_poly_mode_t;

typedef enum {
	chOutCV = 0,      // ansible's own CV/Gate jacks (+ ii follower passthrough)
	chOutI2cJF = 1,   // direct i2c to Just Friends (JF_ADDR)
	chOutI2cER301 = 2,// direct i2c to ER-301 (ER301_1)
	chOutMIDI = 3,    // MIDI note out
} chord_output_mode_t;

typedef struct {
	u8 root_note;        // 0-11 (C..B)
	u8 scale;             // 0-6, indexes SCALE_INT
	s8 octave_shift;       // -3..+3
	chord_poly_mode_t poly_mode;
	u8 pattern;            // 0-7, currently just a stored/recalled root+scale+octave snapshot
	chord_output_mode_t output_mode;

	u8 held_category;      // CHORD_CAT_* while row 6 is held, else CHORD_CAT_NONE

	// per-pattern snapshot storage
	u8 pattern_root[CHORD_NUM_PATTERNS];
	u8 pattern_scale[CHORD_NUM_PATTERNS];
	s8 pattern_octave[CHORD_NUM_PATTERNS];

	u8 glyph[8];
} chord_data_t;

extern chord_data_t ch;

typedef struct {
	uint8_t preset;
	chord_data_t ch[GRID_PRESETS];
} chord_state_t;

void default_chord(void);
void init_chord(void);
void resume_chord(void);
void ii_chord(uint8_t *d, uint8_t l);
void handler_ChordGridKey(s32 data);
void handler_ChordRefresh(s32 data);
void handler_ChordKey(s32 data);
void handler_ChordTr(s32 data);
void handler_ChordTrNormal(s32 data);
void refresh_chord(void);
