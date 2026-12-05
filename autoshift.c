//
//  autoshift.c
//  AutoShift: pulls a singing voice onto the notes of a key and scale.
//
//  Copyright (c) 2026 Lukeco11
//  SPDX-License-Identifier: MIT
//
//  How it works, in three steps that repeat all the time:
//
//    1. Listen. A low-passed, down-sampled copy of the track (about 8 kHz) is
//       searched for its repeating period with the YIN method, every 8 ms.
//       That gives the note being sung, and whether it's a note at all (an
//       "s" or a breath has no pitch, and is left alone).
//
//    2. Decide. The nearest note in the chosen key and scale is the target.
//       Retune sets how fast the voice is pulled there: 1 ms snaps hard (the
//       robotic effect), a few hundred ms only fixes notes that stay out of
//       tune and keeps vibrato and slides.
//
//    3. Shift. The voice is cut into short overlapping slices, one pitch
//       period apart (PSOLA). Playing the slices back closer together raises
//       the pitch, further apart lowers it, without changing the speed or the
//       character of the voice. The delay is about 8 ms.
//
//  It's for one voice at a time (a lead vocal, a whistle, a mono synth line),
//  not chords. Put it on the track as a Track FX.
//

#include <string.h>
#include "1010music_plugin.h"

#define kPi				3.14159265f

// Memory in the buffer (SDRAM)
#define kRingSize		2048		// Input history, full rate (43 ms at 48 kHz); power of 2
#define kRingMask		(kRingSize - 1)
#define kDecSize		512			// Down-sampled history
#define kDecMask		(kDecSize - 1)
#define kMaxLag			127			// Longest period searched, in down-sampled samples

#define kBufferFloats	(kRingSize + kDecSize + 2 * (kMaxLag + 2))

// The pitch search works on a copy of the newest down-sampled audio in the
// state block, which is much faster memory than the buffer
#define kSnapSize		248			// Samples (16-bit): window + longest lag
#define kSnapPeak		2047.0f		// Copy scaled to +/-2047, so sums of squares fit in 32 bits

// Pitch detection
#define kDecRate		8000.0f		// Target rate of the down-sampled copy
#define kMinHz			70.0f		// Lowest note detected (about C#2)
#define kMaxHz			1300.0f		// Highest (about E6)
#define kLowpassHz		1200.0f		// Before down-sampling
#define kWindowSec		0.016f		// Analysis window
#define kHop			384			// Full-rate samples per analysis (8 ms)
#define kYinThreshold	0.15f		// First dip below this is the period
#define kVoicedMax		0.35f		// Above this, it isn't a pitched sound
#define kGateRms		0.002f		// Below this (about -54 dBFS), it's silence
#define kHangover		3			// Analyses a lost pitch is held for, to ride over glitches

// Notes and correction
#define kCentreSec		0.06f		// Vibrato averaging time for choosing the target note
#define kJump			0.75f		// Semitones: a move this big is a new note, not vibrato
#define kHysteresis		0.2f		// Semitones: stay on a note until another is this much closer
#define kMaxCorrection	7.0f		// Semitones, either way
#define kMaxPredict		0.5f		// Semitones the pitch is predicted to move, at most
#define kChordWindowSec	0.05f		// Track Notes: note-ons this close together are one chord

#define kMaxGrains		4


//-----------------------------------------------------------------------------
// Params
//-----------------------------------------------------------------------------

enum
{
	kParamKey,
	kParamScale,
	kParamRetune,
	kParamAmount,
	kParamCount
};

enum
{
	kScaleChromatic,
	kScaleMajor,
	kScaleMinor,
	kScaleHarmMinor,
	kScaleMelMinor,
	kScaleDorian,
	kScalePhrygian,
	kScaleLydian,
	kScaleMixolydian,
	kScaleLocrian,
	kScaleMajPenta,
	kScaleMinPenta,
	kScaleBlues,
	kScaleTrackNotes,	// The notes the track plays, instead of a scale
	kScaleCount
};

static const mp_param_desc k_params[kParamCount] =
{
	// key        label     min    max                        default  unit             curve
	{ "key",     "Key",    0.0f,  11.0f,                     0.0f,    mp_unit_choice,  mp_curve_linear },
	{ "scale",   "Scale",  0.0f,  (float)(kScaleCount - 1),  1.0f,    mp_unit_choice,  mp_curve_linear },
	{ "retune",  "Retune", 1.0f,  1000.0f,                   20.0f,   mp_unit_ms,      mp_curve_exp },
	{ "amount",  "Amount", 0.0f,  1.0f,                      1.0f,    mp_unit_percent, mp_curve_linear },
};

static const char* const k_key_names[] =
{
	"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"
};

static const char* const k_scale_names[kScaleCount] =
{
	"Chromatic", "Major", "Minor", "Harm Minor", "Mel Minor", "Dorian", "Phrygian",
	"Lydian", "Mixolydian", "Locrian", "Maj Penta", "Min Penta", "Blues", "Track Notes"
};

static const char* const* const k_choices[kParamCount] = { k_key_names, k_scale_names, 0, 0 };

// Bit n set: the note n semitones above the key is in the scale
#define N(n)	(1u << (n))
static const unsigned short k_scale_masks[kScaleCount] =
{
	0xFFF,														// Chromatic
	N(0) | N(2) | N(4) | N(5) | N(7) | N(9) | N(11),			// Major
	N(0) | N(2) | N(3) | N(5) | N(7) | N(8) | N(10),			// Minor (natural)
	N(0) | N(2) | N(3) | N(5) | N(7) | N(8) | N(11),			// Harmonic minor
	N(0) | N(2) | N(3) | N(5) | N(7) | N(9) | N(11),			// Melodic minor
	N(0) | N(2) | N(3) | N(5) | N(7) | N(9) | N(10),			// Dorian
	N(0) | N(1) | N(3) | N(5) | N(7) | N(8) | N(10),			// Phrygian
	N(0) | N(2) | N(4) | N(6) | N(7) | N(9) | N(11),			// Lydian
	N(0) | N(2) | N(4) | N(5) | N(7) | N(9) | N(10),			// Mixolydian
	N(0) | N(1) | N(3) | N(5) | N(6) | N(8) | N(10),			// Locrian
	N(0) | N(2) | N(4) | N(7) | N(9),							// Major pentatonic
	N(0) | N(3) | N(5) | N(7) | N(10),							// Minor pentatonic
	N(0) | N(3) | N(5) | N(6) | N(7) | N(10),					// Blues
	0,															// Track Notes: from the notes
};
#undef N


//-----------------------------------------------------------------------------
// State
//-----------------------------------------------------------------------------

// One slice of voice being played back: a Hann-windowed copy of the input,
// read at a fixed delay
typedef struct
{
	int		left;		// Samples still to play; 0 = free
	int		lag;		// Read delay, whole samples
	float	frac;		// ... and the fraction
	float	gain;
	float	last;		// The sample read last time: this time's older neighbour
	float	c, s;		// Window phase as a rotating (cos, sin) pair: no cosf per sample
	float	cd, sd;		// Rotation per sample
} at_grain;

// Everything reset() clears
typedef struct
{
	unsigned	wpos;			// Newest sample in the ring
	unsigned	filled;			// Valid samples in the ring (the buffer starts as garbage)
	float		z[4];			// Low-pass filter history (two biquads)
	float		dec_sum;		// Full-rate samples summed for the next down-sampled one
	unsigned	dec_count;		// ... and how many
	unsigned	dpos;			// Newest down-sampled sample
	unsigned	dfilled;		// Valid down-sampled samples

	unsigned	an_active;		// An analysis is in progress
	unsigned	an_start;		// Its window's first sample, in the down-sampled ring
	unsigned	an_tau;			// Next lag to compute
	unsigned	an_age;			// Samples since it started

	unsigned	voiced;			// Currently hearing a pitched sound
	unsigned	hang;			// Analyses since the pitch was last found
	float		period;			// Period used for slicing, full-rate samples
	float		midi;			// Sung note, as a fractional MIDI note
	float		midi_age;		// How old that measurement was when it was made, samples
	float		slope;			// How fast the sung note is moving, semitones per sample
	float		centre;			// The sung note averaged over vibrato: picks the target
	unsigned	since_result;	// Samples since the last measurement
	int			target;			// Target MIDI note, or -1
	float		correction;		// Smoothed correction being applied, semitones

	float		countdown;		// Samples until the next slice starts
	float		mark_delay;		// Where the last slice was taken from, samples back
	at_grain	grains[kMaxGrains];

	unsigned	note_mask;		// Track Notes: pitch classes of the latest note or chord
	unsigned	since_note;		// Samples since the last note-on

	short		snap[kSnapSize];	// The audio being searched (newest at the end)
} at_run;

typedef struct
{
	const mp_host_api*	host;
	float*		ring;			// kRingSize floats
	float*		dec;			// kDecSize floats
	float*		diff;			// YIN difference, kMaxLag + 2
	float*		cmnd;			// YIN normalized difference, kMaxLag + 2

	float		sample_rate;
	unsigned	dec_factor;		// Full-rate samples per down-sampled one
	float		dec_scale;		// 1 / dec_factor
	unsigned	tau_min, tau_max, window;	// In down-sampled samples
	float		latency;		// Target read delay for slices, samples
	float		unvoiced_period;	// Slice spacing when there's no pitch
	unsigned	chord_window;	// In samples
	float		centre_coeff;	// Vibrato averaging, per analysis
	float		lp1[5];			// Low-pass biquad 1: b0 b1 b2 a1 a2
	float		lp2[5];			// ... and 2

	at_run		run;
} at_state;


//-----------------------------------------------------------------------------
// Helpers
//-----------------------------------------------------------------------------

// RBJ low-pass biquad coefficients
static void lowpass_coeffs(float* c, float fc, float q, float sr)
{
	float w0 = 2.0f * kPi * fc / sr;
	float cw = cosf(w0);
	float alpha = sinf(w0) / (2.0f * q);
	float a0 = 1.0f + alpha;
	c[0] = 0.5f * (1.0f - cw) / a0;
	c[1] = (1.0f - cw) / a0;
	c[2] = c[0];
	c[3] = -2.0f * cw / a0;
	c[4] = (1.0f - alpha) / a0;
}

// Sum of squared differences between x[0..n) and the same stretch tau samples
// earlier, x[-tau..n-tau): YIN's d(tau). Comparing the newest window with older
// audio (rather than the other way round) keeps the pitch up to date.
//
// Samples are within +/-2047, so each square is under 2^24 and a window's
// sum fits in 32 bits.
static float square_diff(const short* x, unsigned tau, unsigned n)
{
	const short* y = x - tau;
	unsigned s0 = 0, s1 = 0, s2 = 0, s3 = 0;
	unsigned j = 0;
	for (; j + 4 <= n; j += 4)
	{
		int d0 = x[j] - y[j];
		int d1 = x[j + 1] - y[j + 1];
		int d2 = x[j + 2] - y[j + 2];
		int d3 = x[j + 3] - y[j + 3];
		s0 += (unsigned)(d0 * d0);
		s1 += (unsigned)(d1 * d1);
		s2 += (unsigned)(d2 * d2);
		s3 += (unsigned)(d3 * d3);
	}
	for (; j < n; j++)
	{
		int d = x[j] - y[j];
		s0 += (unsigned)(d * d);
	}
	return (float)(s0 + s1) + (float)(s2 + s3);
}

// The note in mask (bit per pitch class, C = bit 0) nearest to midi. Stays on
// prev unless another note is clearly closer, so a wobbly voice between two
// notes doesn't flip back and forth.
static int nearest_note(float midi, unsigned mask, int prev)
{
	int base = (int)floorf(midi + 0.5f);
	int best = -1;
	float best_dist = 100.0f;

	for (int o = -6; o <= 6; o++)
	{
		int n = base + o;
		if (n < 0)
			continue;
		if ((mask >> (n % 12)) & 1u)
		{
			float d = fabsf(midi - (float)n);
			if (d < best_dist)
			{
				best_dist = d;
				best = n;
			}
		}
	}

	if (0 <= prev  &&  best != prev  &&  ((mask >> (prev % 12)) & 1u)
		&&  fabsf(midi - (float)prev) < best_dist + kHysteresis)
		best = prev;

	return best;
}


//-----------------------------------------------------------------------------
// Pitch detection (YIN), spread over blocks so no block costs much more
// than another
//-----------------------------------------------------------------------------

// An analysis found no pitch
static void no_pitch(at_state* st)
{
	at_run* r = &st->run;
	if (r->voiced  &&  r->hang < kHangover)
	{
		r->hang++;			// Keep the last pitch for a moment, but stop predicting
		r->slope = 0.0f;
	}
	else
	{
		r->voiced = 0;
		r->slope = 0.0f;
		r->target = -1;
		r->period = st->unvoiced_period;
	}
}

// Turns the finished difference function into a pitch (or none)
static void finish_analysis(at_state* st)
{
	at_run* r = &st->run;
	const float* diff = st->diff;
	float* cmnd = st->cmnd;
	unsigned tau_max = st->tau_max;

	// Cumulative mean normalized difference
	float cum = 0.0f;
	cmnd[0] = 1.0f;
	for (unsigned tau = 1; tau <= tau_max; tau++)
	{
		cum += diff[tau];
		cmnd[tau] = (1e-12f < cum) ? diff[tau] * (float)tau / cum : 1.0f;
	}

	// The first dip under the threshold, followed down to its bottom. Taking
	// the first (shortest) period avoids locking an octave low.
	unsigned best = 0;
	for (unsigned tau = st->tau_min; tau <= tau_max; tau++)
	{
		if (cmnd[tau] < kYinThreshold)
		{
			while (tau + 1 <= tau_max  &&  cmnd[tau + 1] < cmnd[tau])
				tau++;
			best = tau;
			break;
		}
	}
	if (best == 0)
	{
		best = st->tau_min;
		for (unsigned tau = st->tau_min + 1; tau <= tau_max; tau++)
			if (cmnd[tau] < cmnd[best])
				best = tau;
	}

	unsigned n = st->window;
	if (cmnd[best] < kVoicedMax  &&  best < tau_max)
	{
		// Between-sample accuracy: fit a parabola through the dip
		float shift = 0.0f;
		float a = diff[best - 1], b = diff[best], c = diff[best + 1];
		float den = a - 2.0f * b + c;
		if (1e-20f < den)
			shift = 0.5f * (a - c) / den;
		if (shift < -0.5f)
			shift = -0.5f;
		if (0.5f < shift)
			shift = 0.5f;

		float period = ((float)best + shift) * (float)st->dec_factor;
		float midi = 69.0f + 17.3123405f * logf(st->sample_rate / (period * 440.0f));	// 12 / ln 2

		// The measurement describes the middle of what was compared, which is
		// already some milliseconds old. Note how fast the pitch is moving, so
		// the correction can aim at where it is now (vibrato, slides).
		float age = 0.5f * (float)((n + best) * st->dec_factor) + (float)r->an_age;
		float slope = 0.0f;
		if (r->voiced  &&  r->hang == 0)
		{
			float dt = (float)r->since_result + r->midi_age - age;
			float dm = midi - r->midi;
			if (16.0f < dt  &&  fabsf(dm) < 1.0f)		// Not a jump to another note
				slope = dm / dt;
		}

		// The note the voice is centred on: vibrato averaged out, but a jump
		// to another note is followed at once
		if (r->voiced  &&  fabsf(midi - r->centre) < kJump)
			r->centre += st->centre_coeff * (midi - r->centre);
		else
			r->centre = midi;

		r->period = period;
		r->midi = midi;
		r->midi_age = age;
		r->slope = slope;
		r->since_result = 0;
		r->voiced = 1;
		r->hang = 0;
	}
	else
		no_pitch(st);
}

// Does this block's share of the analysis. Each analysis compares the newest
// window of the down-sampled signal with itself at every lag, and takes
// about kHop samples to finish.
static void analysis_step(at_state* st, unsigned frames)
{
	at_run* r = &st->run;
	unsigned span = st->window + st->tau_max;

	if (!r->an_active)
	{
		if (r->dfilled < span)
			return;			// Not enough history yet

		// Copy the newest audio into the state block, scaled to its peak.
		// Measure the newest window's loudness on the way: silence has no
		// pitch, and isn't worth searching.
		const float* dec = st->dec;
		unsigned start = (r->dpos + kDecSize + 1 - span) & kDecMask;
		unsigned quiet = span - st->window;
		float peak = 0.0f, energy = 0.0f;
		for (unsigned j = 0; j < span; j++)
		{
			float v = dec[(start + j) & kDecMask];
			peak = fmaxf(peak, fabsf(v));
			if (quiet <= j)
				energy += v * v;
		}
		if (energy <= kGateRms * kGateRms * (float)st->window)
		{
			no_pitch(st);
			return;
		}

		float scale = kSnapPeak / peak;
		for (unsigned j = 0; j < span; j++)
		{
			float v = dec[(start + j) & kDecMask] * scale;
			r->snap[j] = (short)(v + ((0.0f <= v) ? 0.5f : -0.5f));
		}

		r->an_tau = 1;
		r->an_age = 0;
		r->an_active = 1;
	}

	unsigned lags = (frames * st->tau_max + kHop - 1) / kHop;
	const short* x = r->snap + st->tau_max;		// The newest window
	while (lags != 0  &&  r->an_tau <= st->tau_max)
	{
		st->diff[r->an_tau] = square_diff(x, r->an_tau, st->window);
		r->an_tau++;
		lags--;
	}

	if (st->tau_max < r->an_tau)
	{
		finish_analysis(st);
		r->an_active = 0;
	}
}


//-----------------------------------------------------------------------------
// Pitch shifting (PSOLA)
//-----------------------------------------------------------------------------

// Starts a slice two periods long. Slices are taken from the input one
// period apart, so neighbouring slices line up; which one is taken keeps the
// delay near st->latency (some are used twice when shifting up, some skipped
// when shifting down).
static void start_grain(at_state* st, float ratio)
{
	at_run* r = &st->run;
	float h = r->period;		// Half the slice length

	// The slice is centred h samples from now; take the one-period mark
	// whose delay keeps the read delay (mark + h) near the latency
	float md = r->mark_delay;
	float m = floorf((md - (st->latency - h)) / h + 0.5f);
	md -= m * h;
	float lag = md + h;
	while (lag < 2.0f)
	{
		md += h;
		lag += h;
	}
	while ((float)(kRingSize - 4) < lag)
	{
		md -= h;
		lag -= h;
	}
	r->mark_delay = md;

	// A free slot, or the one nearest its end
	at_grain* g = &r->grains[0];
	for (unsigned i = 1; i < kMaxGrains  &&  g->left != 0; i++)
		if (r->grains[i].left < g->left)
			g = &r->grains[i];

	g->lag = (int)lag;
	g->frac = lag - (float)g->lag;
	g->left = (int)(2.0f * h);
	g->gain = 1.0f / ratio;		// Slices overlap more when shifting up; keep the level
	g->last = ((unsigned)g->lag + 1u < r->filled) ? st->ring[(r->wpos - (unsigned)g->lag - 1u) & kRingMask] : 0.0f;
	g->c = 1.0f;
	g->s = 0.0f;
	g->cd = cosf(kPi / h);
	g->sd = sinf(kPi / h);
}


//-----------------------------------------------------------------------------
// init, reset, process
//-----------------------------------------------------------------------------

static void at_reset(void* state)
{
	at_state* st = (at_state*)state;
	memset(&st->run, 0, sizeof(st->run));
	st->run.target = -1;
	st->run.period = st->unvoiced_period;
	st->run.since_note = st->chord_window;
}

static void at_init(void* state, const mp_init_info* info)
{
	at_state* st = (at_state*)state;
	float sr = info->sample_rate;

	st->host = info->host;
	st->sample_rate = sr;

	float* buf = (float*)info->buffer;
	st->ring = buf;
	st->dec = buf + kRingSize;
	st->diff = st->dec + kDecSize;
	st->cmnd = st->diff + kMaxLag + 2;

	unsigned dec = (unsigned)(sr / kDecRate + 0.5f);
	if (dec < 1)
		dec = 1;
	float dec_rate = sr / (float)dec;
	st->dec_factor = dec;
	st->dec_scale = 1.0f / (float)dec;

	st->tau_min = (unsigned)(dec_rate / kMaxHz);
	if (st->tau_min < 2)
		st->tau_min = 2;
	st->tau_max = (unsigned)ceilf(dec_rate / kMinHz);
	if (kMaxLag < st->tau_max)
		st->tau_max = kMaxLag;
	st->window = (unsigned)(dec_rate * kWindowSec + 0.5f);
	if (kSnapSize - st->tau_max < st->window)
		st->window = kSnapSize - st->tau_max;

	// Slices are read about half the longest period behind the input: the
	// least delay that always has a slice to take
	st->latency = 0.5f * (float)(st->tau_max * dec) + 16.0f;
	st->unvoiced_period = 0.005f * sr;
	st->chord_window = (unsigned)(kChordWindowSec * sr);
	st->centre_coeff = 1.0f - expf(-(float)kHop / (kCentreSec * sr));

	// Down-sampling averages dec_factor samples, then a fourth-order
	// Butterworth low-pass at the lower rate removes the rest of the highs
	lowpass_coeffs(st->lp1, kLowpassHz, 0.5411961f, dec_rate);
	lowpass_coeffs(st->lp2, kLowpassHz, 1.3065630f, dec_rate);

	at_reset(state);

	if (st->host != 0  &&  st->host->log != 0)
		st->host->log("AutoShift 1.1 ready");
}

// The allowed pitch classes for this block (bit 0 = C)
static unsigned allowed_notes(at_state* st, const mp_fx_block* blk)
{
	at_run* r = &st->run;
	unsigned scale = (unsigned)(blk->params[kParamScale] + 0.5f);
	if (kScaleCount <= scale)
		scale = kScaleCount - 1;

	if (scale == kScaleTrackNotes)
	{
		// The latest note or chord the track played. Note-offs are ignored
		// (they don't always arrive): the notes stay until the next ones.
		for (unsigned i = 0; i < blk->note_count; i++)
		{
			const mp_note_evt* e = &blk->notes[i];
			if (e->type != MP_NOTE_ON)
				continue;
			if (st->chord_window <= r->since_note + e->offset)
				r->note_mask = 0;		// A new note or chord, not part of the last one
			r->note_mask |= 1u << (e->note % 12);
			r->since_note = 0u - e->offset;	// Counts from the note, after this block's += frames
		}
		r->since_note += blk->frames;
		if (st->chord_window < r->since_note)
			r->since_note = st->chord_window;

		return (r->note_mask != 0) ? r->note_mask : 0xFFFu;
	}

	unsigned key = (unsigned)(blk->params[kParamKey] + 0.5f) % 12;
	unsigned rel = k_scale_masks[scale];
	unsigned mask = ((rel << key) | (rel >> (12 - key))) & 0xFFFu;
	return mask;
}

static void at_process(void* state, const mp_fx_block* blk)
{
	at_state* st = (at_state*)state;
	at_run* r = &st->run;
	const unsigned frames = blk->frames;

	unsigned mask = allowed_notes(st, blk);

	// Listen: this block's share of the pitch detection
	analysis_step(st, frames);

	// Decide: the target note and how far to move toward it
	float goal = 0.0f;
	if (r->voiced)
	{
		// Where the pitch is now: slices started in this block carry audio from
		// about (period - latency) samples from now
		float lead = r->midi_age + (float)r->since_result + 0.5f * (float)frames + r->period - st->latency;
		if (lead < 0.0f)
			lead = 0.0f;
		float predict = r->slope * lead;
		if (predict < -kMaxPredict)
			predict = -kMaxPredict;
		if (kMaxPredict < predict)
			predict = kMaxPredict;
		float midi = r->midi + predict;

		r->target = nearest_note(r->centre, mask, r->target);
		if (0 <= r->target)
			goal = blk->params[kParamAmount] * ((float)r->target - midi);
	}
	if (goal < -kMaxCorrection)
		goal = -kMaxCorrection;
	if (kMaxCorrection < goal)
		goal = kMaxCorrection;

	float retune = blk->params[kParamRetune] * 0.001f;
	if (retune < 0.0005f)
		retune = 0.0005f;
	float alpha = 1.0f - expf(-(float)frames / (retune * st->sample_rate));
	r->correction += alpha * (goal - r->correction);
	float ratio = expf(r->correction * 0.0577622650f);	// 2^(semitones / 12)

	// Shift, sample by sample
	float* const restrict ring = st->ring;
	float* const restrict dec = st->dec;
	const float* c1 = st->lp1;
	const float* c2 = st->lp2;
	float z0 = r->z[0], z1 = r->z[1], z2 = r->z[2], z3 = r->z[3];

	for (unsigned i = 0; i < frames; i++)
	{
		float x = 0.5f * (blk->in_l[i] + blk->in_r[i]);

		// Input history
		r->wpos = (r->wpos + 1) & kRingMask;
		ring[r->wpos] = x;
		if (r->filled < kRingSize)
			r->filled++;

		// Down-sample and low-pass for the pitch detector
		r->dec_sum += x;
		if (st->dec_factor <= ++r->dec_count)
		{
			float xd = r->dec_sum * st->dec_scale;
			r->dec_sum = 0.0f;
			r->dec_count = 0;

			float y1 = c1[0] * xd + z0;
			z0 = c1[1] * xd - c1[3] * y1 + z1;
			z1 = c1[2] * xd - c1[4] * y1;
			float y2 = c2[0] * y1 + z2;
			z2 = c2[1] * y1 - c2[3] * y2 + z3;
			z3 = c2[2] * y1 - c2[4] * y2;

			r->dpos = (r->dpos + 1) & kDecMask;
			dec[r->dpos] = y2;
			if (r->dfilled < kDecSize)
				r->dfilled++;
		}

		// Start slices one shifted period apart
		r->mark_delay += 1.0f;
		r->countdown -= 1.0f;
		if (r->countdown <= 0.0f)
		{
			start_grain(st, ratio);
			r->countdown += r->period / ratio;
		}

		// Play the slices
		float out = 0.0f;
		for (unsigned k = 0; k < kMaxGrains; k++)
		{
			at_grain* g = &r->grains[k];
			if (g->left <= 0)
				continue;

			// Interpolate between this sample and the older one, which is the
			// one read last time: one read of the (slower) buffer per sample
			float a = ((unsigned)g->lag < r->filled) ? ring[(r->wpos - (unsigned)g->lag) & kRingMask] : 0.0f;
			float v = a + g->frac * (g->last - a);
			g->last = a;
			out += g->gain * (0.5f - 0.5f * g->c) * v;

			float c = g->c * g->cd - g->s * g->sd;
			g->s = g->s * g->cd + g->c * g->sd;
			g->c = c;
			g->left--;
		}

		blk->out_l[i] = out;
		blk->out_r[i] = out;
	}

	r->since_result += frames;
	if (r->an_active)
		r->an_age += frames;

	// Flush tiny filter values so silence doesn't slow the CPU (denormals)
	r->z[0] = (fabsf(z0) < 1e-20f) ? 0.0f : z0;
	r->z[1] = (fabsf(z1) < 1e-20f) ? 0.0f : z1;
	r->z[2] = (fabsf(z2) < 1e-20f) ? 0.0f : z2;
	r->z[3] = (fabsf(z3) < 1e-20f) ? 0.0f : z3;
}


//-----------------------------------------------------------------------------
// Descriptor
//-----------------------------------------------------------------------------

const mp_fx_desc mp_autoshift_desc =
{
	MP_ABI_VERSION,
	"com.lukeco11.autoshift",	// id: never change it once people use it
	"AutoShift",				// name
	MP_VERSION(1, 1, 0),
	kParamCount,
	k_params,
	-1,							// No X-Y pad: track insert only
	-1,
	sizeof(at_state),
	kBufferFloats * sizeof(float),
	at_init,
	at_reset,
	at_process,
	0,							// No tail
	MP_FX_CONTEXT_INSERT,		// One voice on one track; on the main mix it would hear chords
	k_choices,
	"Lukeco11",					// creator
	MP_CATEGORY_OTHER,
};

MP_FX_ENTRY(mp_autoshift_desc);
