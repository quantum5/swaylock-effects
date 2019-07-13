#define _XOPEN_SOURCE 700
#include <omp.h>
#include <limits.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <time.h>
#include <stdio.h>
#include "effects.h"
#include "log.h"

// glib might or might not have already defined MIN,
// depending on whether we have pixbuf or not...
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

extern char **environ;

static void blur_h(uint32_t *dest, uint32_t *src, int width, int height,
		int radius) {
	const int minradius = radius < width ? radius : width;

#pragma omp parallel for
	for (int y = 0; y < height; ++y) {
		uint32_t *srow = src + y * width;
		uint32_t *drow = dest + y * width;

		// 'range' is float, because floating point division is usually faster
		// than integer division.
		int r_acc = 0;
		int g_acc = 0;
		int b_acc = 0;
		float range = minradius;

		// Accumulate the range (0..radius)
		for (int x = 0; x < minradius; ++x) {
			r_acc += (srow[x] & 0xff0000) >> 16;
			g_acc += (srow[x] & 0x00ff00) >> 8;
			b_acc += (srow[x] & 0x0000ff);
		}

		// Deal with the main body
		for (int x = 0; x < width; ++x) {
			if (x >= minradius) {
				r_acc -= (srow[x - radius] & 0xff0000) >> 16;
				g_acc -= (srow[x - radius] & 0x00ff00) >> 8;
				b_acc -= (srow[x - radius] & 0x0000ff);
				range -= 1;
			}

			if (x < width - minradius) {
				r_acc += (srow[x + radius] & 0xff0000) >> 16;
				g_acc += (srow[x + radius] & 0x00ff00) >> 8;
				b_acc += (srow[x + radius] & 0x0000ff);
				range += 1;
			}

			drow[x] = 0 |
				(int)(r_acc / range) << 16 |
				(int)(g_acc / range) << 8 |
				(int)(b_acc / range);
		}
	}
}

static void blur_v(uint32_t *dest, uint32_t *src, int width, int height,
		int radius) {
	const int minradius = radius < height ? radius : height;

#pragma omp parallel for
	for (int x = 0; x < width; ++x) {
		uint32_t *scol = src + x;
		uint32_t *dcol = dest + x;

		// 'range' is float, because floating point division is usually faster
		// than integer division.
		int r_acc = 0;
		int g_acc = 0;
		int b_acc = 0;
		float range = minradius;

		// Accumulate the range (0..radius)
		for (int y = 0; y < minradius; ++y) {
			r_acc += (scol[y * width] & 0xff0000) >> 16;
			g_acc += (scol[y * width] & 0x00ff00) >> 8;
			b_acc += (scol[y * width] & 0x0000ff);
		}

		// Deal with the main body
		for (int y = 0; y < height; ++y) {
			if (y >= minradius) {
				r_acc -= (scol[(y - radius) * width] & 0xff0000) >> 16;
				g_acc -= (scol[(y - radius) * width] & 0x00ff00) >> 8;
				b_acc -= (scol[(y - radius) * width] & 0x0000ff);
				range -= 1;
			}

			if (y < height - minradius) {
				r_acc += (scol[(y + radius) * width] & 0xff0000) >> 16;
				g_acc += (scol[(y + radius) * width] & 0x00ff00) >> 8;
				b_acc += (scol[(y + radius) * width] & 0x0000ff);
				range += 1;
			}

			dcol[y * width] = 0 |
				(int)(r_acc / range) << 16 |
				(int)(g_acc / range) << 8 |
				(int)(b_acc / range);
		}
	}
}

static void blur_once(uint32_t *dest, uint32_t *src, uint32_t *scratch,
		int width, int height, int radius) {
	blur_h(scratch, src, width, height, radius);
	blur_v(dest, scratch, width, height, radius);
}

// This effect_blur function, and the associated blur_* functions,
// are my own adaptations of code in yvbbrjdr's i3lock-fancy-rapid:
// https://github.com/yvbbrjdr/i3lock-fancy-rapid
static void effect_blur(uint32_t *dest, uint32_t *src, int width, int height, int scale,
		int radius, int times) {
	uint32_t *origdest = dest;

	uint32_t *scratch = malloc(width * height * sizeof(*scratch));
	if (!scratch) {
		swaylock_log(LOG_ERROR, "Unable to allocate memory for blur scratch buffer");
		return;
	}
	blur_once(dest, src, scratch, width, height, radius * scale);
	for (int i = 0; i < times - 1; ++i) {
		uint32_t *tmp = src;
		src = dest;
		dest = tmp;
		blur_once(dest, src, scratch, width, height, radius * scale);
	}
	free(scratch);

	// We're flipping between using dest and src;
	// if the last buffer we used was src, copy that over to dest.
	if (dest != origdest)
		memcpy(origdest, dest, width * height * sizeof(*dest));
}

static void effect_pixelate(uint32_t *data, int width, int height, int scale, int factor) {
	factor *= scale;
#pragma omp parallel for
	for (int y = 0; y < height / factor + 1; ++y) {
		for (int x = 0; x < width / factor + 1; ++x) {
			int total_r = 0, total_g = 0, total_b = 0;

			int xstart = x * factor;
			int ystart = y * factor;
			int xlim = MIN(xstart + factor, width);
			int ylim = MIN(ystart + factor, height);

			// Average
			for (int ry = ystart; ry < ylim; ++ry) {
				for (int rx = xstart; rx < xlim; ++rx) {
					int index = ry * width + rx;
					total_r += (data[index] & 0xff0000) >> 16;
					total_g += (data[index] & 0x00ff00) >> 8;
					total_b += (data[index] & 0x0000ff);
				}
			}

			int r = total_r / (factor * factor);
			int g = total_g / (factor * factor);
			int b = total_b / (factor * factor);

			// Fill pixels
			for (int ry = ystart; ry < ylim; ++ry) {
				for (int rx = xstart; rx < xlim; ++rx) {
					int index = ry * width + rx;
					data[index] = r << 16 | g << 8 | b;
				}
			}
		}
	}
}

static void effect_scale(uint32_t *dest, uint32_t *src, int swidth, int sheight,
		double scale) {
	int dwidth = swidth * scale;
	int dheight = sheight * scale;
	double fact = 1.0 / scale;

#pragma omp parallel for
	for (int dy = 0; dy < dheight; ++dy) {
		int sy = dy * fact;
		if (sy >= sheight) continue;
		for (int dx = 0; dx < dwidth; ++dx) {
			int sx = dx * fact;
			if (sx >= swidth) continue;
			dest[dy * dwidth + dx] = src[sy * swidth + sx];
		}
	}
}

static void effect_greyscale(uint32_t *data, int width, int height) {
#pragma omp parallel for
	for (int y = 0; y < height; ++y) {
		for (int x = 0; x < width; ++x) {
			int index = y * width + x;
			int r = (data[index] & 0xff0000) >> 16;
			int g = (data[index] & 0x00ff00) >> 8;
			int b = (data[index] & 0x0000ff);
			int luma = 0.2989 * r + 0.5870 * g + 0.1140 * b;
			if (luma < 0) luma = 0;
			if (luma > 255) luma = 255;
			luma &= 0xFF;
			data[index] = luma << 16 | luma << 8 | luma;
		}
	}
}

static void effect_vignette(uint32_t *data, int width, int height,
		double base, double factor) {
	base = fmin(1, fmax(0, base));
	factor = fmin(1 - base, fmax(0, factor));
#pragma omp parallel for
	for (int y = 0; y < height; ++y) {
		for (int x = 0; x < width; ++x) {

			double xf = (x * 1.0) / width;
			double yf = (y * 1.0) / height;
			double vignette_factor = base + factor
				* 16 * xf * yf * (1.0 - xf) * (1.0 - yf);

			int index = y * width + x;
			int r = (data[index] & 0xff0000) >> 16;
			int g = (data[index] & 0x00ff00) >> 8;
			int b = (data[index] & 0x0000ff);

			r = (int)(r * vignette_factor) & 0xFF;
			g = (int)(g * vignette_factor) & 0xFF;
			b = (int)(b * vignette_factor) & 0xFF;

			data[index] = r << 16 | g << 8 | b;
		}
	}
}

static cairo_surface_t *run_effect(cairo_surface_t *surface, int scale,
		struct swaylock_effect *effect) {
	switch (effect->tag) {
	case EFFECT_BLUR: {
		cairo_surface_t *surf = cairo_image_surface_create(
				CAIRO_FORMAT_RGB24,
				cairo_image_surface_get_width(surface),
				cairo_image_surface_get_height(surface));

		if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
			swaylock_log(LOG_ERROR, "Failed to create surface for blur effect");
			cairo_surface_destroy(surf);
			break;
		}

		effect_blur(
				(uint32_t *)cairo_image_surface_get_data(surf),
				(uint32_t *)cairo_image_surface_get_data(surface),
				cairo_image_surface_get_width(surface),
				cairo_image_surface_get_height(surface),
				scale,
				effect->e.blur.radius, effect->e.blur.times);
		cairo_surface_flush(surf);
		cairo_surface_destroy(surface);
		surface = surf;
		break;
	}

	case EFFECT_PIXELATE: {
		effect_pixelate(
				(uint32_t *)cairo_image_surface_get_data(surface),
				cairo_image_surface_get_width(surface),
				cairo_image_surface_get_height(surface),
				scale,
				effect->e.pixelate.factor);
		cairo_surface_flush(surface);
		break;
	}

	case EFFECT_SCALE: {
		cairo_surface_t *surf = cairo_image_surface_create(
				CAIRO_FORMAT_RGB24,
				cairo_image_surface_get_width(surface) * effect->e.scale,
				cairo_image_surface_get_height(surface) * effect->e.scale);

		if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
			swaylock_log(LOG_ERROR, "Failed to create surface for scale effect");
			cairo_surface_destroy(surf);
			break;
		}

		effect_scale(
				(uint32_t *)cairo_image_surface_get_data(surf),
				(uint32_t *)cairo_image_surface_get_data(surface),
				cairo_image_surface_get_width(surface),
				cairo_image_surface_get_height(surface),
				effect->e.scale);
		cairo_surface_flush(surf);
		cairo_surface_destroy(surface);
		surface = surf;
		break;
	}

	case EFFECT_GREYSCALE: {
		effect_greyscale(
				(uint32_t *)cairo_image_surface_get_data(surface),
				cairo_image_surface_get_width(surface),
				cairo_image_surface_get_height(surface));
		cairo_surface_flush(surface);
		break;
	}

	case EFFECT_VIGNETTE: {
		effect_vignette(
				(uint32_t *)cairo_image_surface_get_data(surface),
				cairo_image_surface_get_width(surface),
				cairo_image_surface_get_height(surface),
				effect->e.vignette.base,
				effect->e.vignette.factor);
		cairo_surface_flush(surface);
		break;
	}


	}

	return surface;
}

static cairo_surface_t *ensure_format(cairo_surface_t *surface) {
	if (cairo_image_surface_get_format(surface) == CAIRO_FORMAT_RGB24) {
		return surface;
	}

	swaylock_log(LOG_DEBUG, "Have to convert surface to CAIRO_FORMAT_RGB24 from %i.",
			(int)cairo_image_surface_get_format(surface));

	cairo_surface_t *surf = cairo_image_surface_create(
			CAIRO_FORMAT_RGB24,
			cairo_image_surface_get_width(surface),
			cairo_image_surface_get_height(surface));
	if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
		swaylock_log(LOG_ERROR, "Failed to create surface for scale effect");
		cairo_surface_destroy(surf);
		return NULL;
	}

	memcpy(
			cairo_image_surface_get_data(surf),
			cairo_image_surface_get_data(surface),
			cairo_image_surface_get_stride(surface) * cairo_image_surface_get_height(surface));
	cairo_surface_destroy(surface);
	return surf;
}

cairo_surface_t *swaylock_effects_run(cairo_surface_t *surface, int scale,
		struct swaylock_effect *effects, int count) {
	surface = ensure_format(surface);
	if (surface == NULL) return NULL;

	for (int i = 0; i < count; ++i) {
		struct swaylock_effect *effect = &effects[i];
		surface = run_effect(surface, scale, effect);
	}

	return surface;
}
