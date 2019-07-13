#ifndef _SWAYLOCK_EFFECTS_H
#define _SWAYLOCK_EFFECTS_H

#include <stdbool.h>

#include "cairo.h"

struct swaylock_effect {
	union {
		struct {
			int radius, times;
		} blur;
		struct {
			int factor;
		} pixelate;
		double scale;
		struct {
			double base;
			double factor;
		} vignette;
	} e;

	enum {
		EFFECT_BLUR,
		EFFECT_PIXELATE,
		EFFECT_SCALE,
		EFFECT_GREYSCALE,
		EFFECT_VIGNETTE,
	} tag;
};

cairo_surface_t *swaylock_effects_run(cairo_surface_t *surface, int scale,
		struct swaylock_effect *effects, int count);

#endif
