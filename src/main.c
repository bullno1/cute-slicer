#include <bgame/entrypoint.h>
#include <bgame/app.h>
#include <bgame/pref.h>
#include <bgame/allocator.h>
#include <bgame/allocator/frame.h>
#include <bgame/utils.h>
#include <bgame/shader.h>
#include <cute.h>
#include <blog.h>
#include <dcimgui.h>
#include <SDL3/SDL_video.h>
#include <barena.h>
#define UFA_ARENA_TYPE barena_t
#include <ufa.h>
#include "gen/checker_shd.h"
#include "gen/grid_shd.h"

typedef struct {
	int x, y;
} ivec2_t;

// Directories remembered from previous file dialogs. Empty means none yet.
BGAME_DEFINE_PREF_SECTION(file_dialog,
	BGAME_PREF_STR(last_open_dir, 4096, ""),
	BGAME_PREF_STR(last_save_dir, 4096, "")
);

BGAME_VAR(bool, app_created) = false;
BGAME_VAR(CF_V2, draw_offset) = { 0 };
BGAME_VAR(float, draw_scale) = 1.f;
BGAME_VAR(bool, draw_grid) = true;
BGAME_VAR(ivec2_t, grid_size) = { 16, 16 };
BGAME_VAR(ivec2_t, grid_offset) = { 0, 0 };
BGAME_VAR(ivec2_t, grid_gap) = { 0, 0 };
BGAME_VAR(CF_Sprite, active_sprite) = { };
BGAME_VAR(CF_Image, active_image) = { };
BGAME_VAR(ivec2_t, selected_pos) = { };
BGAME_VAR(CF_Shader, shd_checker) = { };
BGAME_VAR(CF_Shader, shd_grid) = { };

static ivec2_t grid_pos = { };
static CF_Coroutine current_modal = { };
static CF_MouseButton drag_button = CF_MOUSE_BUTTON_MIDDLE;

typedef struct {
	void (*entry)(void);
} modal_ctx_t;

typedef enum {
	CMD_NONE,
	CMD_LOAD,
	CMD_SAVE,
} cmd_t;

// Distance in pixels from the start of one tile to the start of the next.
static ivec2_t
grid_pitch(void) {
	return (ivec2_t){ grid_size.x + grid_gap.x, grid_size.y + grid_gap.y };
}

// Number of whole tiles that fit along one axis, given the image extent.
static int
grid_count(int extent, int offset, int size, int gap) {
	int usable = extent - offset;
	if (usable < size) { return 0; }
	// n tiles need n * size + (n - 1) * gap pixels.
	return (usable + gap) / (size + gap);
}

static int
grid_cols(void) {
	return grid_count(active_image.w, grid_offset.x, grid_size.x, grid_gap.x);
}

static int
grid_rows(void) {
	return grid_count(active_image.h, grid_offset.y, grid_size.y, grid_gap.y);
}

// Top-left pixel of a tile in image space (y grows downward).
static ivec2_t
tile_origin(ivec2_t pos) {
	ivec2_t pitch = grid_pitch();
	return (ivec2_t){
		grid_offset.x + pos.x * pitch.x,
		grid_offset.y + pos.y * pitch.y,
	};
}

// Top-left corner of a tile in world space (sprite centered at origin, y up).
static CF_V2
tile_world_top_left(ivec2_t pos) {
	ivec2_t origin = tile_origin(pos);
	return cf_v2(
		-active_sprite.w * 0.5f + origin.x,
		active_sprite.h * 0.5f - origin.y
	);
}

static void
handle_resize(void) {
	int window_width, window_height;
	SDL_GetWindowSize(cf_app_get_window(), &window_width, &window_height);
	BLOG_INFO("Window size: %d x %d", window_width, window_height);

	float display_scale = SDL_GetWindowDisplayScale(cf_app_get_window());
	BLOG_INFO("Display scale: %f", display_scale);

	int backbuffer_width, backbuffer_height;
    SDL_GetWindowSizeInPixels(cf_app_get_window(), &backbuffer_width, &backbuffer_height);
	BLOG_INFO("Backbuffer size: %d x %d", backbuffer_width, backbuffer_height);

	int canvas_width  = cf_round((float)backbuffer_width  / display_scale);
	int canvas_height = cf_round((float)backbuffer_height / display_scale);
	BLOG_INFO("Canvas size: %d x %d", canvas_width, canvas_height);

	if (window_width != cf_app_get_width() || window_height != cf_app_get_height()) {
		cf_app_set_size(window_width, window_height);
	}

	cf_app_set_canvas_size(canvas_width, canvas_height);
	cf_draw_projection(cf_ortho_2d(0.f, 0.f, canvas_width, canvas_height));
}

static void
init(int argc, const char** argv) {
	// Cute Framework
	if (!app_created) {
		int width  = 1280;
		int height = 720;

		BLOG_INFO("Creating app");
		int options =
			  CF_APP_OPTIONS_WINDOW_POS_CENTERED_BIT
			| CF_APP_OPTIONS_FILE_SYSTEM_DONT_DEFAULT_MOUNT_BIT
			| CF_APP_OPTIONS_RESIZABLE_BIT
			;
		CF_Result result = cf_make_app("cute-slicer", 0, 0, 0, width, height, options, argv[0]);
		if (result.code != CF_RESULT_SUCCESS) {
			BLOG_FATAL("Could not create app: %s", result.details);
			abort();
		}

		handle_resize();

		// Preferences live in the user directory
		if (bgame_app_mount_user_dir() != NULL) {
			bgame_pref_open("/prefs.json");
		}

		cf_app_init_imgui();
		active_sprite = cf_sprite_defaults();

		app_created = true;
	}

	cf_set_fixed_timestep(60);
	cf_app_set_present_mode(CF_PRESENT_MODE_VSYNC);
	cf_clear_color(0.5f, 0.5f, 0.5f, 1.f);

	bgame_load_draw_shader(&shd_checker, checker_shd_bytecode);
	bgame_load_draw_shader(&shd_grid, grid_shd_bytecode);
}

static void
cleanup(void) {
	cf_image_free(&active_image);
	if (active_sprite.id != cf_sprite_defaults().id) {
		cf_easy_sprite_unload(&active_sprite);
	}

	bgame_pref_close();
	cf_destroy_app();
}

static bool
ends_with(const char* str, const char* suffix) {
	size_t str_len = strlen(str);
	size_t suffix_len = strlen(suffix);

	if (suffix_len > str_len) { return false; }

	return strcmp(str + str_len - suffix_len, suffix) == 0;
}

// Remember the directory containing `filename` for the next dialog.
// `dir` is a field of the `file_dialog` preference section.
static void
remember_dir(char* dir, size_t dir_size, const char* filename) {
	if (filename == NULL) { return; }

	const char* sep = strrchr(filename, '/');
#ifdef _WIN32
	const char* backslash = strrchr(filename, '\\');
	if (backslash != NULL && (sep == NULL || backslash > sep)) { sep = backslash; }
#endif
	// On the web, only the file name is known
	if (sep == NULL) { return; }

	size_t len = (size_t)(sep - filename);
	// Keep the separator for a root directory: "/" or "C:\"
	if (len == 0 || filename[len - 1] == ':') { len += 1; }
	if (len >= dir_size) { return; }

	memcpy(dir, filename, len);
	dir[len] = '\0';

	bgame_pref_commit(file_dialog);
	bgame_pref_flush();
}

static const char*
suggested_dir(const char* dir) {
	return dir[0] != '\0' ? dir : NULL;
}

static bool
modal_yield(void) {
	cf_coroutine_yield(cf_coroutine_currently_running());
	return true;
}

static void
modal_wrapper(CF_Coroutine coro) {
	bgame_reload_block_t reload_block = bgame_block_reload();

	modal_ctx_t ctx = *(modal_ctx_t*)cf_coroutine_get_udata(coro);
	ctx.entry();

	bgame_unblock_reload(reload_block);
}

static void
start_modal(void(*entry)(void)) {
	if (current_modal.id != 0) { return; }

	modal_ctx_t ctx = {
		.entry = entry,
	};
	current_modal = cf_make_coroutine(modal_wrapper, 0, &ctx);
	cf_coroutine_resume(current_modal);
}

static void
drag(void) {
	CF_MouseButton button = drag_button;
	CF_V2 start_pos = { cf_mouse_x(), -cf_mouse_y() };
	CF_V2 original_offset = draw_offset;

	while (cf_mouse_down(button) && modal_yield()) {
		CF_V2 current_pos = { cf_mouse_x(), -cf_mouse_y() };
		draw_offset = cf_add(original_offset, cf_sub(current_pos, start_pos));
	}
}

static void
open_image(void) {
	barena_t arena;
	barena_init(&arena, bgame_arena_pool);

	ufa_filter_t filters[] = {
		{
			.name = "PNG image",
			.pattern = "png",
		},
	};

	ufa_open_file_t* open_file = ufa_begin_open_file((ufa_config_t){
		.arena = &arena,
		.memalign = barena_memalign,
		.parent_window = cf_app_get_window(),
		.filters = filters,
		.num_filters = CF_ARRAY_SIZE(filters),
		.directory = suggested_dir(bgame_pref(file_dialog).last_open_dir),
	});

	while (modal_yield() && ufa_check_open_file(open_file) == UFA_PENDING) {
	}

	if (ufa_check_open_file(open_file) != UFA_OK) {
		goto end;
	}

	remember_dir(
		bgame_pref_edit(file_dialog).last_open_dir,
		sizeof(bgame_pref_edit(file_dialog).last_open_dir),
		ufa_get_open_file_name(open_file)
	);

	size_t file_size = ufa_get_open_file_size(open_file);
	void* buf = barena_memalign(&arena, file_size, 1);
	if (ufa_read_open_file(open_file, buf, &file_size) != UFA_OK) {
		BLOG_ERROR("Could not read file: %s", ufa_get_open_file_error(open_file));
		goto end;
	}

	CF_Image new_image = { };
	CF_Result result = cf_image_load_png_from_memory(buf, file_size, &new_image);
	if (result.code != CF_RESULT_SUCCESS) {
		BLOG_ERROR("Could decode image: %s", result.details);
		goto end;
	}

	// The renderer expects premultiplied alpha but the image must stay straight
	// for saving, so premultiply a temporary copy for display only.
	size_t num_pixels = (size_t)new_image.w * (size_t)new_image.h;
	CF_Image display_image = {
		.w = new_image.w,
		.h = new_image.h,
		.pix = barena_memalign(&arena, sizeof(CF_Pixel) * num_pixels, _Alignof(CF_Pixel)),
	};
	memcpy(display_image.pix, new_image.pix, sizeof(CF_Pixel) * num_pixels);
	cf_image_premultiply(&display_image);

	CF_Sprite new_sprite = cf_make_easy_sprite_from_pixels(display_image.pix, display_image.w, display_image.h);
	if (active_sprite.id != cf_sprite_defaults().id) {
		cf_easy_sprite_unload(&active_sprite);
	}
	cf_image_free(&active_image);

	active_sprite = new_sprite;
	active_image = new_image;

	draw_scale = 1.f;
	draw_offset = cf_v2(0.f);

	BLOG_INFO("Loaded %s", ufa_get_open_file_name(open_file));

end:
	ufa_end_open_file(open_file);
}

static void
save_slice(void) {
	barena_t arena;
	barena_init(&arena, bgame_arena_pool);
	void* png = NULL;

	ufa_filter_t filters[] = {
		{
			.name = "PNG image",
			.pattern = "png",
		},
	};

	ufa_save_file_t* save_file = ufa_begin_save_file((ufa_config_t){
		.arena = &arena,
		.memalign = barena_memalign,
		.parent_window = cf_app_get_window(),
		.filters = filters,
		.num_filters = CF_ARRAY_SIZE(filters),
		.directory = suggested_dir(bgame_pref(file_dialog).last_save_dir),
		.suggested_name = "grid.png",
	});

	while (modal_yield() && ufa_check_save_file(save_file) == UFA_PENDING) {
	}

	if (ufa_check_save_file(save_file) != UFA_OK) {
		goto end;
	}

	remember_dir(
		bgame_pref_edit(file_dialog).last_save_dir,
		sizeof(bgame_pref_edit(file_dialog).last_save_dir),
		ufa_get_save_file_name(save_file)
	);

	CF_Image slice = {
		.w = grid_size.x,
		.h = grid_size.y,
		.pix = barena_memalign(&arena, sizeof(CF_Pixel) * grid_size.x * grid_size.y, _Alignof(CF_Pixel)),
	};

	ivec2_t origin = tile_origin(selected_pos);
	for (int y = 0; y < grid_size.y; ++y) {
		int pix_y = cf_clamp(origin.y + y, 0, active_image.h - 1);

		for (int x = 0; x < grid_size.x; ++x) {
			int pix_x = cf_clamp(origin.x + x, 0, active_image.w - 1);

			slice.pix[y * slice.w + x] = active_image.pix[pix_y * active_image.w + pix_x];
		}
	}

	int png_len = 0;
	CF_Result result = cf_image_save_png_to_memory(&slice, &png, &png_len);
	if (result.code != CF_RESULT_SUCCESS) {
		BLOG_ERROR("Could not encode image: %s", result.details);
		goto end;
	}

	if (ufa_write_save_file(save_file, png, &(size_t){ png_len }) != UFA_OK) {
		BLOG_ERROR("Could not save image: %s", ufa_get_save_file_error(save_file));
		goto end;
	}

	BLOG_INFO("Saved %s", ufa_get_save_file_name(save_file));

end:
	cf_free(png);
	ufa_end_save_file(save_file);
}

static void
update(void) {
	if (cf_app_was_resized()) {
		handle_resize();
	}

	cf_app_update(NULL);

	cmd_t cmd = CMD_NONE;

	if (ImGui_Begin("Slicer", NULL, ImGuiWindowFlags_AlwaysAutoResize)) {
		if (ImGui_Button("Load image")) {
			cmd = CMD_LOAD;
		}
		ImGui_Separator();

		ImGui_InputFloatEx("Zoom", &draw_scale, 0.1f, 0.2f, "%f", ImGuiInputTextFlags_None);
		ImGui_InputInt2("Grid size", &grid_size.x, ImGuiInputTextFlags_None);
		ImGui_InputInt2("Grid offset", &grid_offset.x, ImGuiInputTextFlags_None);
		ImGui_InputInt2("Grid gap", &grid_gap.x, ImGuiInputTextFlags_None);
		ImGui_Checkbox("Show grid", &draw_grid);
		grid_size.x = cf_max(1, grid_size.x);
		grid_size.y = cf_max(1, grid_size.y);
		grid_offset.x = cf_max(0, grid_offset.x);
		grid_offset.y = cf_max(0, grid_offset.y);
		grid_gap.x = cf_max(0, grid_gap.x);
		grid_gap.y = cf_max(0, grid_gap.y);

		ImGui_Separator();
		ImGui_LabelText("Grid x", "%d", grid_pos.x);
		ImGui_LabelText("Grid y", "%d", grid_pos.y);
		ImGui_LabelText("Width", "%d", active_image.w);
		ImGui_LabelText("Height", "%d", active_image.h);

		ImGui_Separator();
		ImGui_LabelText("Cols", "%d", grid_cols());
		ImGui_LabelText("Rows", "%d", grid_rows());

		ImGui_Separator();
		if (ImGui_Button("Save")) {
			cmd = CMD_SAVE;
		}
	}
	ImGui_End();

	if (cf_mouse_just_pressed(CF_MOUSE_BUTTON_MIDDLE)) {
		drag_button = CF_MOUSE_BUTTON_MIDDLE;
		start_modal(drag);
	} else if (cf_mouse_just_pressed(CF_MOUSE_BUTTON_RIGHT)) {
		drag_button = CF_MOUSE_BUTTON_RIGHT;
		start_modal(drag);
	}

	draw_scale += cf_mouse_wheel_motion() * 0.1f;
	draw_scale = cf_max(draw_scale, 0.1f);

	CF_V2 world_mouse;
	BGAME_SCOPE(cf_draw_push(), cf_draw_pop()) {
		cf_draw_translate_v2(draw_offset);
		cf_draw_scale(draw_scale, draw_scale);
		world_mouse = cf_screen_to_world(cf_v2(cf_mouse_x(), cf_mouse_y()));
		cf_draw_translate_v2(draw_offset);
		cf_draw_scale(draw_scale, draw_scale);
		ivec2_t pitch = grid_pitch();
		grid_pos.x = cf_clamp(
			(int)cf_floor((active_sprite.w * 0.5f + world_mouse.x - grid_offset.x) / (float)pitch.x),
			0, cf_max(0, grid_cols() - 1)
		);
		grid_pos.y = cf_clamp(
			(int)cf_floor((active_sprite.h * 0.5f - world_mouse.y - grid_offset.y) / (float)pitch.y),
			0, cf_max(0, grid_rows() - 1)
		);
	}

	ImGuiIO* io = ImGui_GetIO();
	if (!io->WantCaptureMouse) {
		if (cf_mouse_just_pressed(CF_MOUSE_BUTTON_LEFT)) {
			selected_pos = grid_pos;
		}
	}

	if (!io->WantCaptureKeyboard) {
		if (cf_key_just_pressed(CF_KEY_UP)) {
			selected_pos.y -= 1;
		}

		if (cf_key_just_pressed(CF_KEY_DOWN)) {
			selected_pos.y += 1;
		}

		if (cf_key_just_pressed(CF_KEY_LEFT)) {
			selected_pos.x -= 1;
		}

		if (cf_key_just_pressed(CF_KEY_RIGHT)) {
			selected_pos.x += 1;
		}

		selected_pos.x = cf_clamp(selected_pos.x, 0, cf_max(0, grid_cols() - 1));
		selected_pos.y = cf_clamp(selected_pos.y, 0, cf_max(0, grid_rows() - 1));

		if (cf_key_down(CF_KEY_LCTRL) || cf_key_down(CF_KEY_LCTRL)) {
			if (cf_key_just_pressed(CF_KEY_O)) {
				cmd = CMD_LOAD;
			}

			if (cf_key_just_pressed(CF_KEY_S)) {
				cmd = CMD_SAVE;
			}
		}
	}

	if (current_modal.id != 0) {
		cf_coroutine_resume(current_modal);
		if (cf_coroutine_state(current_modal) == CF_COROUTINE_STATE_DEAD) {
			cf_destroy_coroutine(current_modal);
			current_modal.id = 0;
		}
	}

	switch (cmd) {
		case CMD_NONE:
			break;
		case CMD_LOAD:
			start_modal(open_image);
			break;
		case CMD_SAVE:
			start_modal(save_slice);
			break;
	}

	BGAME_SCOPE(cf_draw_push_shape_aa(0.f), cf_draw_pop_shape_aa())
	BGAME_SCOPE(cf_draw_push_shader(shd_checker), cf_draw_pop_shader())
	{
		cf_draw_set_uniform_v2("u_grid_size", cf_v2(grid_size.x, grid_size.y));
		cf_draw_set_uniform_float("u_screen_w", cf_app_get_width());
		cf_draw_set_uniform_float("u_screen_h", cf_app_get_height());
		cf_draw_set_uniform_color("u_color1", cf_make_color_hex(0xcccccc));
		cf_draw_set_uniform_color("u_color2", cf_make_color_hex(0x999999));
		cf_draw_box(
			cf_make_aabb_pos_w_h(cf_v2(0.f), cf_app_get_width(), cf_app_get_height()),
			0.f,
			0.f
		);
	}

	BGAME_SCOPE(cf_draw_push(), cf_draw_pop()) {
		cf_draw_translate_v2(draw_offset);
		cf_draw_scale(draw_scale, draw_scale);

		if (active_sprite.easy_sprite_id != cf_sprite_defaults().id) {

			if (draw_grid) {
				BGAME_SCOPE(
					cf_draw_push_shader(shd_grid),
					cf_draw_pop_shader()
				) {
					cf_draw_set_uniform_v2("u_grid_size", cf_v2(grid_size.x, grid_size.y));
					cf_draw_set_uniform_v2("u_grid_offset", cf_v2(grid_offset.x, grid_offset.y));
					cf_draw_set_uniform_v2("u_grid_gap", cf_v2(grid_gap.x, grid_gap.y));
					cf_draw_set_uniform_color("u_grid_color", cf_make_color_rgba(0, 0, 0, 255));
					cf_draw_set_uniform_float("u_line_width", 1.0f);
					cf_draw_sprite(&active_sprite);
				}
			} else {
				cf_draw_sprite(&active_sprite);
			}

			CF_Aabb bounding_box = cf_make_aabb_pos_w_h(cf_v2(0.f), active_sprite.w, active_sprite.h);

			BGAME_SCOPE(
				cf_draw_push_color(cf_color_black()),
				cf_draw_pop_color()
			) {
				cf_draw_box(bounding_box, 1.f, 0.1f);
			}

			if (cf_contains_point(bounding_box, world_mouse)) {
				BGAME_SCOPE(
					cf_draw_push_color(cf_make_color_rgba(255, 255, 255, 255)),
					cf_draw_pop_color()
				) {
					CF_Aabb hovered_cell = cf_make_aabb_from_top_left(
						tile_world_top_left(grid_pos),
						grid_size.x, grid_size.y
					);
					cf_draw_box(hovered_cell, 1.0f, 0.1f);
				}
			}

			BGAME_SCOPE(
				cf_draw_push_color(cf_make_color_rgba(255, 255, 255, 255)),
				cf_draw_pop_color()
			) {
				CF_Aabb selected_cell = cf_make_aabb_from_top_left(
					tile_world_top_left(selected_pos),
					grid_size.x, grid_size.y
				);
				cf_draw_box(selected_cell, 0.1f, 0.5f + cf_sin(CF_SECONDS * 5.f) * 0.2f);
			}
		}
	}

	cf_app_draw_onto_screen(true);
}

BGAME_APP {
	.company = "bullno1",
	.name = "cute-slicer",
	.init = init,
	.cleanup = cleanup,
	.update = update,
};
