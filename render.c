#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <wayland-client.h>
#include "cairo.h"
#include "background-image.h"
#include "swaylock.h"
#include "log.h"
#include "ext-session-lock-v1-client-protocol.h"

// glib might or might not have already defined MIN,
// depending on whether we have pixbuf or not...
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

#define M_PI 3.14159265358979323846
const float TYPE_INDICATOR_RANGE = M_PI / 3.0f;

static void set_color_for_state(cairo_t *cairo, struct swaylock_state *state,
		struct swaylock_colorset *colorset) {
	if (state->input_state == INPUT_STATE_CLEAR) {
		cairo_set_source_u32(cairo, colorset->cleared);
	} else if (state->auth_state == AUTH_STATE_VALIDATING) {
		cairo_set_source_u32(cairo, colorset->verifying);
	} else if (state->auth_state == AUTH_STATE_INVALID) {
		cairo_set_source_u32(cairo, colorset->wrong);
	} else {
		if (state->xkb.caps_lock && state->args.show_caps_lock_indicator) {
			cairo_set_source_u32(cairo, colorset->caps_lock);
		} else if (state->xkb.caps_lock && !state->args.show_caps_lock_indicator &&
				state->args.show_caps_lock_text) {
			uint32_t inputtextcolor = state->args.colors.text.input;
			state->args.colors.text.input = state->args.colors.text.caps_lock;
			cairo_set_source_u32(cairo, colorset->input);
			state->args.colors.text.input = inputtextcolor;
		} else {
			cairo_set_source_u32(cairo, colorset->input);
		}
	}
}

static void surface_frame_handle_done(void *data, struct wl_callback *callback,
		uint32_t time) {
	struct swaylock_surface *surface = data;

	wl_callback_destroy(callback);
	surface->frame = NULL;

	if (!fade_is_complete(&surface->fade)) {
		fade_update(&surface->fade, time);
	}
	render(surface);
}

static const struct wl_callback_listener surface_frame_listener = {
	.done = surface_frame_handle_done,
};

static bool render_frame(struct swaylock_surface *surface);

static void timetext(struct swaylock_surface *surface, char **tstr, char **dstr) {
	static char dbuf[256];
	static char tbuf[256];

	time_t t = time(NULL);
	struct tm *tm = localtime(&t);
	*tstr = tm && surface->state->args.timestr &&
		strftime(tbuf, sizeof(tbuf), surface->state->args.timestr, tm) ? tbuf : NULL;
	*dstr = tm && surface->state->args.datestr &&
		strftime(dbuf, sizeof(dbuf), surface->state->args.datestr, tm) ? dbuf : NULL;
}

static void paint_target(struct swaylock_surface *surface, cairo_t *cairo,
		int width, int height) {
	struct swaylock_args *args = &surface->state->args;
	cairo_save(cairo);
	cairo_set_operator(cairo, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_u32(cairo, args->colors.background);
	cairo_paint(cairo);
	if (surface->image && args->mode != BACKGROUND_MODE_SOLID_COLOR) {
		cairo_surface_t *image = scale_background_image(surface->image,
			args->mode, width, height);
		if (image) {
			cairo_set_operator(cairo, CAIRO_OPERATOR_OVER);
			render_background_image(cairo, image, 1);
			cairo_surface_destroy(image);
		}
	}
	cairo_restore(cairo);
}

static void paint_screenshot(struct swaylock_surface *surface, cairo_t *cairo,
		int width, int height) {
	cairo_surface_t *image = surface->screencopy.original_image;
	cairo_save(cairo);
	cairo_scale(cairo, (double)width / cairo_image_surface_get_width(image),
		(double)height / cairo_image_surface_get_height(image));
	cairo_set_operator(cairo, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_surface(cairo, image, 0, 0);
	cairo_pattern_set_filter(cairo_get_source(cairo), CAIRO_FILTER_BILINEAR);
	cairo_pattern_set_extend(cairo_get_source(cairo), CAIRO_EXTEND_PAD);
	cairo_paint(cairo);
	cairo_restore(cairo);
}

static bool cache_fade_target(struct swaylock_surface *surface, int width, int height) {
	if (surface->fade_target) {
		if (cairo_image_surface_get_width(surface->fade_target) == width &&
				cairo_image_surface_get_height(surface->fade_target) == height) {
			return true;
		}
		cairo_surface_destroy(surface->fade_target);
	}
	cairo_surface_t *image = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
	cairo_t *cairo = cairo_create(image);
	paint_target(surface, cairo, width, height);
	bool ok = cairo_status(cairo) == CAIRO_STATUS_SUCCESS;
	cairo_destroy(cairo);
	if (!ok) {
		cairo_surface_destroy(image);
		image = NULL;
	}
	surface->fade_target = image;
	return ok;
}

void render(struct swaylock_surface *surface) {
	struct swaylock_state *state = surface->state;

	int buffer_width = surface->width * surface->scale;
	int buffer_height = surface->height * surface->scale;
	if (buffer_width == 0 || buffer_height == 0) {
		return; // not yet configured
	}

	if ((!surface->dirty && !surface->fade.target_time && !surface->needs_ack) ||
			(surface->frame && !surface->needs_ack)) {
		// Nothing to do or frame already pending
		return;
	}

	struct pool_buffer temporary = {0};
	bool resized = buffer_width != surface->last_buffer_width ||
		buffer_height != surface->last_buffer_height;
	bool fading = !fade_is_complete(&surface->fade);
	if (resized || surface->needs_ack || surface->fade.target_time) {
		struct pool_buffer *buffer = NULL;
		if (fading) {
			buffer = get_next_buffer(state->shm, surface->fade_buffers,
				buffer_width, buffer_height);
		}
		if (!buffer) {
			buffer = create_buffer(state->shm, &temporary, buffer_width, buffer_height,
				WL_SHM_FORMAT_ARGB8888);
		}
		if (!buffer) {
			swaylock_log(LOG_ERROR, "Failed to create new buffer for frame background.");
			return;
		}

		cairo_t *cairo = buffer->cairo;
		if (fading) {
			paint_screenshot(surface, cairo, buffer_width, buffer_height);
			// Blend the fully composited background rather than repainting it each frame.
			if (surface->fade.alpha > 0 &&
					cache_fade_target(surface, buffer_width, buffer_height)) {
				render_background_image(cairo, surface->fade_target, surface->fade.alpha);
			}
		} else if (surface->fade.target_time &&
				cache_fade_target(surface, buffer_width, buffer_height)) {
			cairo_set_operator(cairo, CAIRO_OPERATOR_SOURCE);
			render_background_image(cairo, surface->fade_target, 1);
		} else {
			paint_target(surface, cairo, buffer_width, buffer_height);
		}
		if (!fading && surface->fade.target_time) {
			surface->fade.target_time = 0;
			if (surface->fade_target) {
				cairo_surface_destroy(surface->fade_target);
				surface->fade_target = NULL;
			}
			cairo_surface_destroy(surface->screencopy.original_image);
			surface->screencopy.original_image = NULL;
			destroy_buffer(&surface->fade_buffers[0]);
			destroy_buffer(&surface->fade_buffers[1]);
		}

		wl_surface_attach(surface->surface, buffer->buffer, 0, 0);
		wl_surface_damage_buffer(surface->surface, 0, 0, INT32_MAX, INT32_MAX);
		surface->last_buffer_width = buffer_width;
		surface->last_buffer_height = buffer_height;
	}

	// It is possible for the surface scale to change even if the wl_buffer size hasn't
	wl_surface_set_buffer_scale(surface->surface, surface->scale);

	// Background animation alone doesn't change the indicator.
	if (surface->dirty || resized) {
		surface->dirty = !render_frame(surface);
	}
	if (surface->needs_ack) {
		ext_session_lock_surface_v1_ack_configure(surface->ext_session_lock_surface_v1,
			surface->configure_serial);
		surface->needs_ack = false;
	}
	if (!surface->frame) {
		surface->frame = wl_surface_frame(surface->surface);
		wl_callback_add_listener(surface->frame, &surface_frame_listener, surface);
	}
	wl_surface_commit(surface->surface);

	destroy_buffer(&temporary);
}

static void configure_font_drawing(cairo_t *cairo, struct swaylock_state *state,
		enum wl_output_subpixel subpixel, int arc_radius) {
	cairo_font_options_t *fo = cairo_font_options_create();
	cairo_font_options_set_hint_style(fo, CAIRO_HINT_STYLE_FULL);
	cairo_font_options_set_antialias(fo, CAIRO_ANTIALIAS_SUBPIXEL);
	cairo_font_options_set_subpixel_order(fo, to_cairo_subpixel_order(subpixel));

	cairo_set_font_options(cairo, fo);
	cairo_select_font_face(cairo, state->args.font,
		CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
	if (state->args.font_size > 0) {
		cairo_set_font_size(cairo, state->args.font_size);
	} else {
		cairo_set_font_size(cairo, arc_radius / 3.0f);
	}
	cairo_font_options_destroy(fo);
}

static bool render_frame(struct swaylock_surface *surface) {
	struct swaylock_state *state = surface->state;

	// First, compute the text that will be drawn, if any, since this
	// determines the size/positioning of the surface

	char attempts[4]; // like i3lock: count no more than 999
	const char *text = NULL;
	char *text_l1 = NULL, *text_l2 = NULL;
	const char *layout_text = NULL;

	bool draw_indicator = state->args.indicator || (state->args.show_indicator &&
		state->auth_state != AUTH_STATE_GRACE &&
		(state->auth_state != AUTH_STATE_IDLE ||
			state->input_state != INPUT_STATE_IDLE || state->fingerprint_msg ||
			state->args.indicator_idle_visible));

	if (draw_indicator) {
		if (state->input_state == INPUT_STATE_CLEAR) {
			// This message has highest priority
			text = state->args.text_cleared;
		} else if (state->auth_state == AUTH_STATE_VALIDATING) {
			text = state->args.text_verifying;
		} else if (state->auth_state == AUTH_STATE_INVALID) {
			text = state->args.text_wrong;
		} else if (state->fingerprint_msg) {
			text = state->fingerprint_msg;
		} else {
			// Caps Lock has higher priority
			if (state->xkb.caps_lock && state->args.show_caps_lock_text) {
				text = state->args.text_caps_lock;
			} else if (state->args.show_failed_attempts &&
					state->failed_attempts > 0) {
				if (state->failed_attempts > 999) {
					text = "999+";
				} else {
					snprintf(attempts, sizeof(attempts), "%d", state->failed_attempts);
					text = attempts;
				}
			}

			if (!text && state->args.clock) {
				timetext(surface, &text_l1, &text_l2);
				if (!text_l1 || !text_l2) {
					text = text_l1 ? text_l1 : text_l2;
				}
			}

			if (state->xkb.keymap) {
				xkb_layout_index_t num_layout = xkb_keymap_num_layouts(state->xkb.keymap);
				if (!state->args.hide_keyboard_layout &&
						(state->args.show_keyboard_layout || num_layout > 1)) {
					xkb_layout_index_t curr_layout = 0;

					// advance to the first active layout (if any)
					while (curr_layout < num_layout &&
						xkb_state_layout_index_is_active(state->xkb.state,
							curr_layout, XKB_STATE_LAYOUT_EFFECTIVE) != 1) {
						++curr_layout;
					}
					// will handle invalid index if none are active
					layout_text = xkb_keymap_layout_get_name(state->xkb.keymap, curr_layout);
				}
			}
		}
	}

	// Compute the size of the buffer needed
	int arc_radius = state->args.radius * surface->scale;
	int arc_thickness = state->args.thickness * surface->scale;
	int buffer_diameter = (arc_radius + arc_thickness) * 2;
	int buffer_width = buffer_diameter;
	int buffer_height = buffer_diameter;

	if (text || text_l1 || layout_text) {
		cairo_set_antialias(state->test_cairo, CAIRO_ANTIALIAS_BEST);
		configure_font_drawing(state->test_cairo, state, surface->subpixel, arc_radius);

		if (text) {
			cairo_text_extents_t extents;
			cairo_text_extents(state->test_cairo, text, &extents);
			if (buffer_width < extents.width) {
				buffer_width = extents.width;
			}
		}
		if (text_l1 && text_l2) {
			cairo_text_extents_t extents;
			cairo_text_extents(state->test_cairo, text_l1, &extents);
			if (buffer_width < extents.width) {
				buffer_width = ceil(extents.width);
			}
			cairo_save(state->test_cairo);
			cairo_set_font_size(state->test_cairo, arc_radius / 6.0f);
			cairo_text_extents(state->test_cairo, text_l2, &extents);
			if (buffer_width < extents.width) {
				buffer_width = ceil(extents.width);
			}
			cairo_restore(state->test_cairo);
		}
		if (layout_text) {
			cairo_text_extents_t extents;
			cairo_font_extents_t fe;
			double box_padding = 4.0 * surface->scale;
			cairo_text_extents(state->test_cairo, layout_text, &extents);
			cairo_font_extents(state->test_cairo, &fe);
			buffer_height += fe.height + 2 * box_padding;
			if (buffer_width < extents.width + 2 * box_padding) {
				buffer_width = extents.width + 2 * box_padding;
			}
		}
	}
	// Ensure buffer size is multiple of buffer scale - required by protocol
	buffer_height += surface->scale - (buffer_height % surface->scale);
	buffer_width += surface->scale - (buffer_width % surface->scale);

	int subsurf_xpos;
	int subsurf_ypos;

	// Center the indicator unless overridden by the user
	if (state->args.override_indicator_x_position) {
		subsurf_xpos = state->args.indicator_x_position -
			buffer_width / (2 * surface->scale) + 2 / surface->scale;
	} else {
		subsurf_xpos = surface->width / 2 -
			buffer_width / (2 * surface->scale) + 2 / surface->scale;
	}

	if (state->args.override_indicator_y_position) {
		subsurf_ypos = state->args.indicator_y_position -
			(state->args.radius + state->args.thickness);
	} else {
		subsurf_ypos = surface->height / 2 -
			(state->args.radius + state->args.thickness);
	}

	struct pool_buffer *buffer = get_next_buffer(state->shm,
			surface->indicator_buffers, buffer_width, buffer_height);
	if (buffer == NULL) {
		swaylock_log(LOG_ERROR, "No buffer");
		return false;
	}

	// Render the buffer
	cairo_t *cairo = buffer->cairo;
	cairo_set_antialias(cairo, CAIRO_ANTIALIAS_BEST);

	cairo_identity_matrix(cairo);

	// Clear
	cairo_save(cairo);
	cairo_set_source_rgba(cairo, 0, 0, 0, 0);
	cairo_set_operator(cairo, CAIRO_OPERATOR_SOURCE);
	cairo_paint(cairo);
	cairo_restore(cairo);

	if (draw_indicator) {
		// Draw indicator image
		cairo_surface_t *image = state->indicator_image;
		if (image && arc_radius > arc_thickness * 0.5) {
			int height = cairo_image_surface_get_height(image);
			int width = cairo_image_surface_get_width(image);
			int smallest = MIN(height, width);
			double radius = arc_radius - arc_thickness * 0.5;
			double scale = radius * 2 / smallest;
			double x = buffer_width * 0.5 / scale - width * 0.5;
			double y = buffer_diameter * 0.5 / scale - height * 0.5;

			// Create the arc that clips the image
			cairo_arc(cairo,
					buffer_width * 0.5,
					buffer_diameter * 0.5,
					radius,
					0, 2 * M_PI);
			// Scale cairo to make image fit the indicator
			cairo_scale(cairo, scale, scale);
			cairo_set_source_surface(cairo, image, x, y);
			// Scale cairo back
			cairo_scale(cairo, 1 / scale, 1 / scale);
			cairo_fill(cairo);
		}

		// Fill inner circle
		cairo_set_line_width(cairo, 0);
		cairo_arc(cairo, buffer_width / 2, buffer_diameter / 2,
				arc_radius - arc_thickness / 2, 0, 2 * M_PI);
		set_color_for_state(cairo, state, &state->args.colors.inside);
		cairo_fill_preserve(cairo);
		cairo_stroke(cairo);

		// Draw ring
		cairo_set_line_width(cairo, arc_thickness);
		cairo_arc(cairo, buffer_width / 2, buffer_diameter / 2, arc_radius,
				0, 2 * M_PI);
		set_color_for_state(cairo, state, &state->args.colors.ring);
		cairo_stroke(cairo);

		// Draw a message
		configure_font_drawing(cairo, state, surface->subpixel, arc_radius);
		set_color_for_state(cairo, state, &state->args.colors.text);


		if (text) {
			cairo_text_extents_t extents;
			cairo_font_extents_t fe;
			double x, y;
			cairo_text_extents(cairo, text, &extents);
			cairo_font_extents(cairo, &fe);
			x = (buffer_width / 2) -
				(extents.width / 2 + extents.x_bearing);
			y = (buffer_diameter / 2) +
				(fe.height / 2 - fe.descent);

			cairo_move_to(cairo, x, y);
			cairo_show_text(cairo, text);
			cairo_close_path(cairo);
			cairo_new_sub_path(cairo);

		} else if (text_l1 && text_l2) {
			cairo_save(cairo);
			cairo_text_extents_t extents_l1, extents_l2;
			cairo_font_extents_t fe_l1, fe_l2;
			double x_l1, y_l1, x_l2, y_l2;

			/* Top */

			cairo_text_extents(cairo, text_l1, &extents_l1);
			cairo_font_extents(cairo, &fe_l1);
			x_l1 = (buffer_width / 2) -
				(extents_l1.width / 2 + extents_l1.x_bearing);
			y_l1 = (buffer_diameter / 2) +
				(fe_l1.height / 2 - fe_l1.descent) - arc_radius / 10.0f;

			cairo_move_to(cairo, x_l1, y_l1);
			cairo_show_text(cairo, text_l1);
			cairo_close_path(cairo);
			cairo_new_sub_path(cairo);

			/* Bottom */

			cairo_set_font_size(cairo, arc_radius / 6.0f);
			cairo_text_extents(cairo, text_l2, &extents_l2);
			cairo_font_extents(cairo, &fe_l2);
			x_l2 = (buffer_width / 2) -
				(extents_l2.width / 2 + extents_l2.x_bearing);
			y_l2 = (buffer_diameter / 2) +
				(fe_l2.height / 2 - fe_l2.descent) + arc_radius / 3.5f;

			cairo_move_to(cairo, x_l2, y_l2);
			cairo_show_text(cairo, text_l2);
			cairo_close_path(cairo);
			cairo_new_sub_path(cairo);

			cairo_restore(cairo);
		}

		// Typing indicator: Highlight random part on keypress
		if (state->input_state == INPUT_STATE_LETTER ||
				state->input_state == INPUT_STATE_BACKSPACE) {
			double highlight_start = state->highlight_start * (M_PI / 1024.0);
			cairo_arc(cairo, buffer_width / 2, buffer_diameter / 2,
					arc_radius, highlight_start,
					highlight_start + TYPE_INDICATOR_RANGE);
			if (state->input_state == INPUT_STATE_LETTER) {
				if (state->xkb.caps_lock && state->args.show_caps_lock_indicator) {
					cairo_set_source_u32(cairo, state->args.colors.caps_lock_key_highlight);
				} else {
					cairo_set_source_u32(cairo, state->args.colors.key_highlight);
				}
			} else {
				if (state->xkb.caps_lock && state->args.show_caps_lock_indicator) {
					cairo_set_source_u32(cairo, state->args.colors.caps_lock_bs_highlight);
				} else {
					cairo_set_source_u32(cairo, state->args.colors.bs_highlight);
				}
			}
			cairo_stroke(cairo);

			// Draw borders
			double inner_radius = buffer_diameter / 2.0 - arc_thickness * 1.5;
			double outer_radius = buffer_diameter / 2.0 - arc_thickness / 2.0;

			cairo_set_line_width(cairo, 2.0 * surface->scale);
			cairo_set_source_u32(cairo, state->args.colors.separator);
			cairo_move_to(cairo,
				buffer_width / 2.0 + cos(highlight_start) * inner_radius,
				buffer_diameter / 2.0 + sin(highlight_start) * inner_radius
			);
			cairo_line_to(cairo,
				buffer_width / 2.0 + cos(highlight_start) * outer_radius,
				buffer_diameter / 2.0 + sin(highlight_start) * outer_radius
			);
			cairo_stroke(cairo);

			cairo_move_to(cairo,
				buffer_width / 2.0 + cos(highlight_start + TYPE_INDICATOR_RANGE) * inner_radius,
				buffer_diameter / 2.0 + sin(highlight_start + TYPE_INDICATOR_RANGE) * inner_radius
			);
			cairo_line_to(cairo,
				buffer_width / 2.0 + cos(highlight_start + TYPE_INDICATOR_RANGE) * outer_radius,
				buffer_diameter / 2.0 + sin(highlight_start + TYPE_INDICATOR_RANGE) * outer_radius
			);
			cairo_stroke(cairo);
		}

		// Draw inner + outer border of the circle
		set_color_for_state(cairo, state, &state->args.colors.line);
		cairo_set_line_width(cairo, 2.0 * surface->scale);
		cairo_arc(cairo, buffer_width / 2, buffer_diameter / 2,
				arc_radius - arc_thickness / 2, 0, 2 * M_PI);
		cairo_stroke(cairo);
		cairo_arc(cairo, buffer_width / 2, buffer_diameter / 2,
				arc_radius + arc_thickness / 2, 0, 2 * M_PI);
		cairo_stroke(cairo);

		// display layout text separately
		if (layout_text) {
			cairo_text_extents_t extents;
			cairo_font_extents_t fe;
			double x, y;
			double box_padding = 4.0 * surface->scale;
			cairo_text_extents(cairo, layout_text, &extents);
			cairo_font_extents(cairo, &fe);
			// upper left coordinates for box
			x = (buffer_width / 2) - (extents.width / 2) - box_padding;
			y = buffer_diameter;

			// background box
			cairo_rectangle(cairo, x, y,
				extents.width + 2.0 * box_padding,
				fe.height + 2.0 * box_padding);
			cairo_set_source_u32(cairo, state->args.colors.layout_background);
			cairo_fill_preserve(cairo);
			// border
			cairo_set_source_u32(cairo, state->args.colors.layout_border);
			cairo_stroke(cairo);

			// take font extents and padding into account
			cairo_move_to(cairo,
				x - extents.x_bearing + box_padding,
				y + (fe.height - fe.descent) + box_padding);
			cairo_set_source_u32(cairo, state->args.colors.layout_text);
			cairo_show_text(cairo, layout_text);
			cairo_new_sub_path(cairo);
		}
	}

	// Send Wayland requests
	wl_subsurface_set_position(surface->subsurface, subsurf_xpos, subsurf_ypos);

	wl_surface_set_buffer_scale(surface->child, surface->scale);
	wl_surface_attach(surface->child, buffer->buffer, 0, 0);
	wl_surface_damage_buffer(surface->child, 0, 0, INT32_MAX, INT32_MAX);
	wl_surface_commit(surface->child);

	return true;
}
