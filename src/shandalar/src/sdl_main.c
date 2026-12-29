#include <SDL3/SDL.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "drawcardlib/src/pic.h"
#include "facemaker/src/facemaker_types.h"
#include "deck/src/deck_imgui_interaction.h"
#include "magic/src/global_state.h"
#include "platform/asset_manager.h"
#include "platform/gdi_compat.h"
#include "platform/winuser_compat.h"
#include "platform/winuser_imgui_bridge.h"
#include "platform/winuser_sdl_compositor.h"
#include "statwin/statwin.h"
#include "shandalar_internal.h"
#include "adventure_imgui.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>

EM_JS(void, load_shandalar_asset_bundle, (), {
  const bundleUrl = Module.locateFile
    ? Module.locateFile("shandalar-assets.js")
    : "./shandalar-assets.js";
  import(bundleUrl)
    .then((bundle) => {
      const bundleModule = Object.create(Module);
      bundleModule.setStatus = () => {};
      const createDataFile = Module.FS_createDataFile;
      bundleModule.FS_createDataFile = (parent, name, ...args) => {
        const path = name ? `${parent}/${name}` : parent;
        try {
          FS.unlink(path);
        } catch (error) {
          // Most bundle files will not exist yet.
        }
        return createDataFile(parent, name, ...args);
      };
      return bundle.default(bundleModule);
    })
    .then(() => console.log("Shandalar asset bundle loaded"))
    .catch((error) => console.error("Failed to load Shandalar asset bundle:", error));
});
#endif

extern int g_worker_should_exit;
extern int g_worker_exit_code;
extern int g_ui_ready;
extern int g_mouse_button_down;
extern HWND g_main_hwnd;

int shandalar_runtime_init(const char *asset_root);
void shandalar_runtime_shutdown(void);
void ShutdownGraphicsSystem(void);
extern int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE prevInstance, PSTR cmdLine, int nShowCmd);
extern int WINAPI FacemakerWinMain(HINSTANCE hInstance, HINSTANCE prevInstance, PSTR cmdLine, int nShowCmd);

static BOOL pump_shandalar_win32_ui(BOOL wait);
static BOOL pump_deckbuilder_ui(BOOL wait);
static BOOL pump_duel_ui(BOOL wait);

static SDL_Window *g_window;
static SDL_Renderer *g_renderer;
static SDL_Texture *g_texture;
static uint32_t *g_rgba;
static int g_texture_width;
static int g_texture_height;
static int g_quit_requested;
static int g_facemaker_host_active;
static int g_deckbuilder_host_active;
static int g_duel_host_active;

static void handle_window_close(const SDL_Event *event)
{
#ifndef __EMSCRIPTEN__
  if (event->type == SDL_EVENT_QUIT ||
      event->type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
  {
    /* Legacy input loops can ignore the pump's return value indefinitely.
     * Match x64-port: close the native process directly from every host UI. */
    exit(0);
  }
#else
  (void)event;
#endif
}

static int legacy_key(SDL_Keycode key)
{
  switch (key)
  {
  case SDLK_RETURN:
    return 0x1c0d;
  case SDLK_KP_ENTER:
    return 0x1c0d;
  case SDLK_ESCAPE:
    return 0x011b;
  case SDLK_BACKSPACE:
    return 0x0e08;
  case SDLK_DELETE:
    return 0x5300;
  case SDLK_INSERT:
    return 0x5200;
  case SDLK_HOME:
  case SDLK_KP_7:
    return 0x4700;
  case SDLK_END:
  case SDLK_KP_1:
    return 0x4f00;
  case SDLK_PAGEUP:
  case SDLK_KP_9:
    return 0x4900;
  case SDLK_PAGEDOWN:
  case SDLK_KP_3:
    return 0x5100;
  case SDLK_LEFT:
  case SDLK_KP_4:
    return 0x4b00;
  case SDLK_RIGHT:
  case SDLK_KP_6:
    return 0x4d00;
  case SDLK_UP:
  case SDLK_KP_8:
    return 0x4800;
  case SDLK_DOWN:
  case SDLK_KP_2:
    return 0x5000;
  default:
    return 0;
  }
}

static int shandalar_mouse_button_mask(Uint8 button)
{
  switch (button)
  {
  case SDL_BUTTON_LEFT:
    return 1;
  case SDL_BUTTON_RIGHT:
    return 2;
  default:
    return 0;
  }
}

static UINT facemaker_virtual_key(SDL_Keycode key)
{
  switch (key)
  {
  case SDLK_LEFT:
    return VK_LEFT;
  case SDLK_RIGHT:
    return VK_RIGHT;
  case SDLK_UP:
    return VK_UP;
  case SDLK_DOWN:
    return VK_DOWN;
  case SDLK_RETURN:
    return 0x0d;
  case SDLK_ESCAPE:
    return 0x1b;
  case SDLK_BACKSPACE:
    return 0x08;
  default:
    return key >= 0 && key <= 0xff ? (UINT)key : 0;
  }
}

static UINT deckbuilder_virtual_key(SDL_Keycode key)
{
  switch (key)
  {
  case SDLK_LEFT:
    return VK_LEFT;
  case SDLK_RIGHT:
    return VK_RIGHT;
  case SDLK_UP:
    return VK_UP;
  case SDLK_DOWN:
    return VK_DOWN;
  case SDLK_HOME:
    return VK_HOME;
  case SDLK_END:
    return VK_END;
  case SDLK_PAGEUP:
    return VK_PRIOR;
  case SDLK_PAGEDOWN:
    return VK_NEXT;
  case SDLK_RETURN:
    return 0x0d;
  case SDLK_ESCAPE:
    return 0x1b;
  case SDLK_BACKSPACE:
    return 0x08;
  case SDLK_DELETE:
    return 0x2e;
  case SDLK_F1:
    return VK_F1;
  case SDLK_F2:
    return VK_F2;
  case SDLK_F3:
    return VK_F3;
  case SDLK_F4:
    return VK_F4;
  case SDLK_F5:
    return VK_F5;
  case SDLK_F6:
    return VK_F6;
  case SDLK_F8:
    return VK_F8;
  case SDLK_F9:
    return VK_F9;
  case SDLK_F10:
    return VK_F10;
  case SDLK_F12:
    return VK_F12;
  default:
    if (key >= 'a' && key <= 'z')
      return (UINT)(key - 'a' + 'A');
    return key >= 0 && key <= 0xff ? (UINT)key : 0;
  }
}

static void forward_facemaker_keyboard_event(const SDL_Event *event)
{
  HWND focus = GetFocus();
  UINT key;
  if (!focus)
    return;
  if (event->type == SDL_EVENT_KEY_DOWN || event->type == SDL_EVENT_KEY_UP)
  {
    key = facemaker_virtual_key(event->key.key);
    if (key)
      PostMessageA(focus, event->type == SDL_EVENT_KEY_DOWN ? WM_KEYDOWN : WM_KEYUP,
                   key, 0);
  }
  else if (event->type == SDL_EVENT_TEXT_INPUT && event->text.text)
  {
    const unsigned char *text = (const unsigned char *)event->text.text;
    while (*text)
      PostMessageA(focus, WM_CHAR, *text++, 0);
  }
}

static void forward_deckbuilder_keyboard_event(const SDL_Event *event)
{
  HWND focus = GetFocus();
  char class_name[32] = {0};
  UINT key;
  if (!focus)
    return;
  GetClassNameA(focus, class_name, sizeof(class_name));
  if ((SDL_strcasecmp(class_name, "EDIT") == 0 ||
       SDL_strcasecmp(class_name, "LISTBOX") == 0 ||
       SDL_strcasecmp(class_name, "COMBOBOX") == 0) &&
      (event->type != SDL_EVENT_KEY_DOWN || event->key.key != SDLK_ESCAPE))
    return;
  if (event->type == SDL_EVENT_KEY_DOWN || event->type == SDL_EVENT_KEY_UP)
  {
    key = deckbuilder_virtual_key(event->key.key);
    if (key)
      PostMessageA(focus, event->type == SDL_EVENT_KEY_DOWN ? WM_KEYDOWN : WM_KEYUP,
                   key, 0);
  }
  else if (event->type == SDL_EVENT_TEXT_INPUT && event->text.text)
  {
    const unsigned char *text = (const unsigned char *)event->text.text;
    while (*text)
      PostMessageA(focus, WM_CHAR, *text++, 0);
  }
}

#ifdef __EMSCRIPTEN__
EM_ASYNC_JS(void, wait_next_frame, (), {
  await new Promise(requestAnimationFrame);
});
#endif

static BOOL pump_facemaker_ui(BOOL wait)
{
  SDL_Event event;
  while (SDL_PollEvent(&event))
  {
    handle_window_close(&event);
    shandalar_win32_sdl_compositor_process_event(g_renderer, &event);
    if (event.type == SDL_EVENT_QUIT)
    {
      g_quit_requested = 1;
      PostQuitMessage(0);
    }
    else
    {
      forward_facemaker_keyboard_event(&event);
    }
  }

  shandalar_window_content_changed(g_main_hwnd);
  SDL_SetRenderDrawColor(g_renderer, 0, 0, 0, 255);
  SDL_RenderClear(g_renderer);
  shandalar_win32_sdl_compositor_present(g_renderer);
  SDL_RenderPresent(g_renderer);

#ifdef __EMSCRIPTEN__
  if (wait)
    wait_next_frame();
  else
    emscripten_sleep(1);
#else
  if (wait)
    SDL_Delay(8);
#endif
  return !g_quit_requested && g_facemaker_host_active;
}

static BOOL pump_deckbuilder_ui(BOOL wait)
{
  SDL_Event event;
  while (SDL_PollEvent(&event))
  {
    handle_window_close(&event);
    shandalar_win32_imgui_process_event(g_renderer, &event);
    if (event.type == SDL_EVENT_QUIT)
    {
      g_quit_requested = 1;
      PostQuitMessage(0);
    }
    else
    {
      forward_deckbuilder_keyboard_event(&event);
    }
  }

  shandalar_win32_runtime_tick();
  shandalar_win32_mm_timers_tick();

  SDL_SetRenderDrawColor(g_renderer, 0, 0, 0, 255);
  SDL_RenderClear(g_renderer);
  shandalar_win32_imgui_begin_frame();
  shandalar_win32_imgui_present(g_renderer);
  shandalar_deck_imgui_interaction_present();
  shandalar_win32_imgui_render(g_renderer);
  SDL_RenderPresent(g_renderer);

#ifdef __EMSCRIPTEN__
  emscripten_sleep(wait ? 8 : 0);
#else
  if (wait)
    SDL_Delay(8);
#endif
  return !g_quit_requested && g_deckbuilder_host_active;
}

static BOOL pump_duel_ui(BOOL wait)
{
  SDL_Event event;
  while (SDL_PollEvent(&event))
  {
    handle_window_close(&event);
    shandalar_win32_imgui_process_event(g_renderer, &event);
    shandalar_win32_sdl_compositor_process_event(g_renderer, &event);
    if (event.type == SDL_EVENT_QUIT)
    {
      g_quit_requested = 1;
      PostQuitMessage(0);
    }
    else
    {
      forward_deckbuilder_keyboard_event(&event);
    }
  }

  shandalar_win32_runtime_tick();
  shandalar_win32_mm_timers_tick();
  shandalar_assets_update();
  SDL_SetRenderDrawColor(g_renderer, 0, 0, 0, 255);
  SDL_RenderClear(g_renderer);
  shandalar_win32_imgui_begin_frame();
  shandalar_win32_imgui_present(g_renderer);
  shandalar_win32_imgui_render(g_renderer);
  SDL_RenderPresent(g_renderer);

#ifdef __EMSCRIPTEN__
  emscripten_sleep(wait ? 8 : 0);
#else
  if (wait)
    SDL_Delay(8);
#endif
  return !g_quit_requested && g_duel_host_active;
}

static int ensure_framebuffer(int width, int height)
{
  if (width <= 0 || height <= 0)
    return 0;
  if (g_texture && g_texture_width == width && g_texture_height == height)
    return 1;
  SDL_DestroyTexture(g_texture);
  SDL_free(g_rgba);
  g_texture = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_ARGB8888,
                                SDL_TEXTUREACCESS_STREAMING, width, height);
  if (!g_texture)
  {
    g_rgba = NULL;
    g_texture_width = 0;
    g_texture_height = 0;
    return 0;
  }
  SDL_SetTextureScaleMode(g_texture, SDL_SCALEMODE_NEAREST);
  g_rgba = (uint32_t *)SDL_malloc((size_t)width * (size_t)height * sizeof(uint32_t));
  if (!g_rgba)
  {
    SDL_DestroyTexture(g_texture);
    g_texture = NULL;
    g_texture_width = 0;
    g_texture_height = 0;
    return 0;
  }
  g_texture_width = width;
  g_texture_height = height;
  return 1;
}

static AdventureDialogDraw g_dialog_draw;
static void *g_dialog_state;

/* The game calls the pump about a thousand times a second. Redrawing the
 * whole screen each time costs most of a CPU core, so the screen is checked
 * at most this often and redrawn only when its pixels or colors changed. */
#define FRAME_CHECK_INTERVAL_NS (SDL_NS_PER_SECOND / 120)
/* A longer pause between checks means another loop (a stat screen, a video,
 * the deck builder or a duel) drew to the window, so redraw regardless. */
#define FRAME_FOREIGN_DRAW_GAP_NS (SDL_NS_PER_SECOND / 20)

static ShandalarDcSnapshot g_frame_snapshot;
static Uint64 g_last_frame_check_ns;
static int g_frame_redraw_needed = 1;

/* skip_interval: check for changes even if the last check was very recent. */
static void present_frame_now(int skip_interval)
{
  Uint64 now = SDL_GetTicksNS();
  Uint64 since_check = now - g_last_frame_check_ns;
  int changed;

  if (!skip_interval && !g_frame_redraw_needed && since_check < FRAME_CHECK_INTERVAL_NS)
    return;
  g_last_frame_check_ns = now;
  changed = shandalar_dc_snapshot_changed(global_main_hdc, &g_frame_snapshot);
  /* An open ImGui dialog draws over the screen and reacts to the mouse on
   * its own, so keep redrawing while it is up. */
  if (!changed && !g_frame_redraw_needed && !g_dialog_draw &&
      since_check < FRAME_FOREIGN_DRAW_GAP_NS)
    return;
  g_frame_redraw_needed = 0;

  if (!ensure_framebuffer(global_screen_width, global_screen_height) ||
      !shandalar_dc_copy_rgba(global_main_hdc, g_rgba,
                              global_screen_width * (int)sizeof(uint32_t)))
  {
    g_frame_redraw_needed = 1;
    return;
  }

  SDL_UpdateTexture(g_texture, NULL, g_rgba,
                    global_screen_width * (int)sizeof(uint32_t));
  SDL_SetRenderDrawColor(g_renderer, 0, 0, 0, 255);
  SDL_RenderClear(g_renderer);
  SDL_RenderTexture(g_renderer, g_texture, NULL, NULL);
  if (g_dialog_draw)
  {
    shandalar_win32_imgui_begin_logical_frame(global_screen_width, global_screen_height);
    int keep_open = g_dialog_draw(g_dialog_state);
    shandalar_win32_imgui_render(g_renderer);
    if (!keep_open)
    {
      g_dialog_draw = NULL;
      g_frame_redraw_needed = 1;
    }
  }
  SDL_RenderPresent(g_renderer);
}

static void present_frame(void)
{
  present_frame_now(0);
}

/* Shows what has been drawn so far without handling input, for loops that
 * draw more than one frame between pumps (the adventure map). */
void shandalar_host_present(void)
{
  present_frame_now(1);
}

int shandalar_host_run_facemaker(const char *asset_root, const char *writable_root)
{
  HDC shandalar_hdc = global_main_hdc;
  int shandalar_width = global_screen_width;
  int shandalar_height = global_screen_height;
  char module_path[1024];
  char cmd_line[16] = "/S";
  int result;

  (void)writable_root;
  SDL_SetWindowTitle(g_window, "Magic: Facemaker");
  SDL_SetRenderLogicalPresentation(g_renderer, 1024, 768,
                                   SDL_LOGICAL_PRESENTATION_LETTERBOX);
  SDL_StartTextInput(g_window);
  if (!shandalar_win32_sdl_compositor_init(g_renderer))
    return 0;

  shandalar_assets_set_root(asset_root);

  SDL_snprintf(module_path, sizeof(module_path), "%s/Facemaker.exe", asset_root);
  shandalar_win32_set_module_path(module_path);
  shandalar_set_default_font_root(asset_root);
  shandalar_win32_set_pump_proc(pump_facemaker_ui);
  shandalar_win32_clear_quit_message();
  g_worker_should_exit = 0;
  g_worker_exit_code = 0;
  g_ui_ready = 0;
  g_mouse_button_down = 0;
  g_facemaker_host_active = 1;

  if (g_graphics_pages[0] || g_graphics_pages[1])
    ShutdownGraphicsSystem();

  result = FacemakerWinMain((HINSTANCE)1, (HINSTANCE)0, cmd_line, SW_SHOW);

  g_facemaker_host_active = 0;
  shandalar_win32_set_pump_proc(NULL);
  shandalar_win32_sdl_compositor_shutdown();
  ShutdownGraphicsSystem();
  global_main_hdc = shandalar_hdc;
  global_screen_width = shandalar_width;
  global_screen_height = shandalar_height;
  SDL_StopTextInput(g_window);
  SDL_StartTextInput(g_window);
  SDL_SetWindowTitle(g_window, "Magic: Shandalar");
  SDL_SetRenderLogicalPresentation(g_renderer, global_screen_width, global_screen_height,
                                   SDL_LOGICAL_PRESENTATION_LETTERBOX);
  return result == 0 && !g_quit_requested;
}

void shandalar_host_begin_deckbuilder(void)
{
  SDL_SetWindowTitle(g_window, "Magic: Deck Builder");
  SDL_SetRenderLogicalPresentation(g_renderer, 1024, 768,
                                   SDL_LOGICAL_PRESENTATION_LETTERBOX);
  SDL_StartTextInput(g_window);
  if (!shandalar_win32_imgui_init(g_window, g_renderer))
  {
    printf("shandalar: deckbuilder imgui init failed\n");
    return;
  }
  shandalar_win32_clear_quit_message();
  g_deckbuilder_host_active = 1;
  shandalar_win32_set_pump_proc(pump_deckbuilder_ui);
}

void shandalar_host_end_deckbuilder(void)
{
  g_deckbuilder_host_active = 0;
  shandalar_win32_set_pump_proc(pump_shandalar_win32_ui);
  shandalar_win32_clear_quit_message();
  shandalar_deck_imgui_interaction_shutdown();
  shandalar_win32_imgui_shutdown();
  SDL_StopTextInput(g_window);
  SDL_StartTextInput(g_window);
  SDL_SetWindowTitle(g_window, "Magic: Shandalar");
  SDL_SetRenderLogicalPresentation(g_renderer, global_screen_width, global_screen_height,
                                   SDL_LOGICAL_PRESENTATION_LETTERBOX);
}

void shandalar_host_begin_duel(void)
{
  SDL_SetWindowTitle(g_window, "Magic: The Gathering");
  SDL_SetRenderLogicalPresentation(g_renderer, 1024, 768,
                                   SDL_LOGICAL_PRESENTATION_LETTERBOX);
  SDL_StartTextInput(g_window);
  if (!shandalar_win32_imgui_init(g_window, g_renderer))
  {
    printf("shandalar: duel imgui init failed\n");
    return;
  }
  shandalar_win32_clear_quit_message();
  g_duel_host_active = 1;
  shandalar_win32_set_pump_proc(pump_duel_ui);
}

void shandalar_host_end_duel(void)
{
  g_duel_host_active = 0;
  shandalar_win32_set_pump_proc(pump_shandalar_win32_ui);
  shandalar_win32_clear_quit_message();
  shandalar_win32_imgui_shutdown();
  SDL_StopTextInput(g_window);
  SDL_StartTextInput(g_window);
  SDL_SetWindowTitle(g_window, "Magic: Shandalar");
  SDL_SetRenderLogicalPresentation(g_renderer, global_screen_width, global_screen_height,
                                   SDL_LOGICAL_PRESENTATION_LETTERBOX);
}

void shandalar_host_pump(void)
{
  SDL_Event event;
  float x;
  float y;
  // Held arrow state (arrows + numpad 2/4/6/8) for diagonal chording.
  // Adventure movement already handles 8 directions via 0x4700/0x4900/0x4f00/0x5100,
  // but plain arrows can only express 4. When two orthogonal arrows are held,
  // synthesize the diagonal keycode instead.
  static int s_up_held = 0;
  static int s_down_held = 0;
  static int s_left_held = 0;
  static int s_right_held = 0;
  static int dialog_buttons;
  static bool dialog_keys[SDL_SCANCODE_COUNT];
  if (g_dialog_draw)
    s_up_held = s_down_held = s_left_held = s_right_held = 0;
  while (SDL_PollEvent(&event))
  {
    handle_window_close(&event);
    /* Resizes, exposes and display changes need a fresh frame even though
     * the game's screen did not change. */
    if (event.type >= SDL_EVENT_WINDOW_FIRST && event.type <= SDL_EVENT_WINDOW_LAST)
      g_frame_redraw_needed = 1;
    // A dialog can close before the matching release or key repeat arrives.
    if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_UP)
    {
      int mask = shandalar_mouse_button_mask(event.button.button);
      if (event.type == SDL_EVENT_MOUSE_BUTTON_UP && (dialog_buttons & mask))
      {
        dialog_buttons &= ~mask;
        if (!g_dialog_draw)
          continue;
      }
      else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN)
      {
        dialog_buttons &= ~mask;
        if (g_dialog_draw)
          dialog_buttons |= mask;
      }
    }
    if (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP)
    {
      SDL_Scancode code = event.key.scancode;
      if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat)
        dialog_keys[code] = g_dialog_draw != NULL;
      if (!g_dialog_draw && dialog_keys[code])
      {
        if (event.type == SDL_EVENT_KEY_UP)
          dialog_keys[code] = false;
        continue;
      }
    }
    if (g_dialog_draw && event.type != SDL_EVENT_QUIT)
    {
      shandalar_win32_imgui_process_event(g_renderer, &event);
      if (event.type != SDL_EVENT_MOUSE_MOTION)
        continue;
    }
    switch (event.type)
    {
    case SDL_EVENT_QUIT:
      g_quit_requested = 1;
      break;
    case SDL_EVENT_MOUSE_MOTION:
      x = event.motion.x;
      y = event.motion.y;
      SDL_RenderCoordinatesFromWindow(g_renderer, x, y, &x, &y);
      g_mouse_x = (int)x;
      g_mouse_y = (int)y;
      break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
      x = event.button.x;
      y = event.button.y;
      SDL_RenderCoordinatesFromWindow(g_renderer, x, y, &x, &y);
      g_mouse_x = (int)x;
      g_mouse_y = (int)y;
      g_mouse_button_down_mask |= shandalar_mouse_button_mask(event.button.button);
      break;
    case SDL_EVENT_MOUSE_BUTTON_UP:
      x = event.button.x;
      y = event.button.y;
      SDL_RenderCoordinatesFromWindow(g_renderer, x, y, &x, &y);
      g_mouse_x = (int)x;
      g_mouse_y = (int)y;
      g_mouse_button_released_mask |= shandalar_mouse_button_mask(event.button.button);
      g_mouse_button_down_mask &= ~shandalar_mouse_button_mask(event.button.button);
      break;
    case SDL_EVENT_KEY_DOWN:
    {
      int key = 0;
      int diagonal = 0;
      switch (event.key.key)
      {
      case SDLK_UP:
      case SDLK_KP_8:
        s_up_held = 1;
        break;
      case SDLK_DOWN:
      case SDLK_KP_2:
        s_down_held = 1;
        break;
      case SDLK_LEFT:
      case SDLK_KP_4:
        s_left_held = 1;
        break;
      case SDLK_RIGHT:
      case SDLK_KP_6:
        s_right_held = 1;
        break;
      default:
        break;
      }
      if (s_up_held && s_left_held)
        diagonal = 0x4700;
      else if (s_up_held && s_right_held)
        diagonal = 0x4900;
      else if (s_down_held && s_left_held)
        diagonal = 0x4f00;
      else if (s_down_held && s_right_held)
        diagonal = 0x5100;
      if (diagonal)
      {
        PushQueuedKeyInput(diagonal);
        break;
      }
      if (event.key.key == SDLK_TAB)
        key = (event.key.mod & SDL_KMOD_SHIFT) ? 0x0f0f : 0x0f09;
      else
        key = legacy_key(event.key.key);
      if (key)
        PushQueuedKeyInput(key);
      break;
    }
    case SDL_EVENT_KEY_UP:
    {
      int diagonal = 0;
      switch (event.key.key)
      {
      case SDLK_UP:
      case SDLK_KP_8:
        s_up_held = 0;
        break;
      case SDLK_DOWN:
      case SDLK_KP_2:
        s_down_held = 0;
        break;
      case SDLK_LEFT:
      case SDLK_KP_4:
        s_left_held = 0;
        break;
      case SDLK_RIGHT:
      case SDLK_KP_6:
        s_right_held = 0;
        break;
      default:
        break;
      }
      if (s_up_held && s_left_held)
        diagonal = 0x4700;
      else if (s_up_held && s_right_held)
        diagonal = 0x4900;
      else if (s_down_held && s_left_held)
        diagonal = 0x4f00;
      else if (s_down_held && s_right_held)
        diagonal = 0x5100;
      if (diagonal)
      {
        PushQueuedKeyInput(diagonal);
      }
      else if (s_up_held)
      {
        PushQueuedKeyInput(0x4800);
      }
      else if (s_down_held)
      {
        PushQueuedKeyInput(0x5000);
      }
      else if (s_left_held)
      {
        PushQueuedKeyInput(0x4b00);
      }
      else if (s_right_held)
      {
        PushQueuedKeyInput(0x4d00);
      }
      break;
    }
    case SDL_EVENT_TEXT_INPUT:
      if (event.text.text && event.text.text[0])
        PushQueuedKeyInput((unsigned char)event.text.text[0]);
      break;
    }
  }
  shandalar_win32_runtime_tick();
  shandalar_win32_mm_timers_tick();
  shandalar_assets_update();
  present_frame();
#ifdef __EMSCRIPTEN__
  wait_next_frame();
#else
  SDL_Delay(1);
#endif
}

void adventure_run_dialog(AdventureDialogDraw draw, void *state)
{
  if (g_dialog_draw || !draw || g_quit_requested)
    return;
  ClearInputAndWaitForMouseRelease();
  if (g_quit_requested)
    return;
  if (!shandalar_win32_imgui_init(g_window, g_renderer))
  {
    SDL_Log("Adventure dialog initialization failed: %s", SDL_GetError());
    return;
  }
  g_dialog_state = state;
  g_dialog_draw = draw;
  while (g_dialog_draw && !g_quit_requested)
    shandalar_host_pump();
  g_dialog_draw = NULL;
  g_dialog_state = NULL;
  g_frame_redraw_needed = 1;
  shandalar_win32_imgui_shutdown();
  SDL_StartTextInput(g_window);
  g_mouse_button_down_mask = g_mouse_button_released_mask = g_mouse_button_mask_snapshot = 0;
  ClearQueuedKeyInput();
}

static BOOL pump_shandalar_win32_ui(BOOL wait)
{
  (void)wait;
  shandalar_host_pump();
  return !g_quit_requested;
}

int main(int argc, char **argv)
{
  char cmd_line[1] = "";
#ifdef __EMSCRIPTEN__
  const char *asset_root = argc > 1 ? argv[1] : "/assets";
#else
  const char *asset_root = argc > 1 ? argv[1] : SHANDALAR_DEFAULT_ASSET_DIR;
#endif
  int result;
  if (!SDL_Init(SDL_INIT_VIDEO))
    return 1;
  if (!shandalar_runtime_init(asset_root))
    return 1;
#ifdef __EMSCRIPTEN__
  load_shandalar_asset_bundle();
  shandalar_assets_prefetch_small_art_cat();
  shandalar_assets_prefetch_med_art_cat();
#endif
  global_screen_width = 0x400;
  global_screen_height = 0x300;
  if (!SDL_CreateWindowAndRenderer("Magic: Shandalar", global_screen_width,
                                   global_screen_height, SDL_WINDOW_RESIZABLE,
                                   &g_window, &g_renderer))
    return 1;
  SDL_SetRenderLogicalPresentation(g_renderer, global_screen_width, global_screen_height,
                                   SDL_LOGICAL_PRESENTATION_LETTERBOX);
  if (!ensure_framebuffer(global_screen_width, global_screen_height))
    return 1;
  statwin_set_renderer(g_renderer);
  SDL_StartTextInput(g_window);
  shandalar_win32_set_pump_proc(pump_shandalar_win32_ui);
  result = WinMain((HINSTANCE)1, (HINSTANCE)0, cmd_line, SW_SHOW);
  shandalar_win32_set_pump_proc(NULL);
  ShutdownGraphicsSystem();
  shandalar_win32_reset();
  shandalar_win32_mm_timers_reset();
  global_main_hdc = NULL;
  shandalar_dc_snapshot_free(&g_frame_snapshot);
  SDL_free(g_rgba);
  SDL_DestroyTexture(g_texture);
  statwin_set_renderer(NULL);
  SDL_DestroyRenderer(g_renderer);
  SDL_DestroyWindow(g_window);
  shandalar_runtime_shutdown();
  SDL_Quit();
  return result;
}
