/*
 * Snepulator
 * Main (SDL + Linux)
 */

#include <stdio.h>
#include <stdlib.h>
#include <errno.h>

#include <GL/gl3w.h>
#include <SDL2/SDL.h>

#include "imgui.h"
#include "imgui_impl_sdl2.h"
#include "imgui_impl_opengl3.h"

extern "C" {
#include "snepulator.h"
#include "util/util.h"
#include "config.h"
#include "gamepad.h"
#include "gamepad_sdl.h"
#include "cpu/z80.h"
#include "video/tms9928a.h"
#include "sound/band_limit.h"
#include "sound/sn76489.h"
#include "sound/ym2413.h"
#include "sms.h"
#include "colecovision.h"
}

#include "gui/input.h"
#include "gui/menubar.h"
#include "gui/open.h"

#include "shader.h"

/* Images */
#include "../images/snepulator_icon.c"

/* Global state */
Snepulator_State state;
bool config_capture_events = false;
SDL_Window *window = NULL;
SDL_GLContext glcontext = NULL;
GLuint active_area_texture = 0;
GLuint backdrop_texture = 0;
ImFont *font;

/* Modal windows */
extern File_Open_State open_state;
bool open_modal_create = false;
bool input_modal_create = false;


/*
 * Display an error message.
 */
void snepulator_error (const char *title, const char *format, ...)
{
    va_list args;
    char message [240] = { '\0' };

    if (state.run != RUN_STATE_EXIT)
    {
        state.run = RUN_STATE_ERROR;
    }
    state.show_gui = true;

    va_start (args, format);
    vsnprintf (message, 240, format, args);
    va_end (args);

    /* All errors get printed to console */
    fprintf (stderr, "%s: %s\n", title, message);

    /* The first reported error gets shown as a pop-up */
    if (state.error_title == NULL)
    {
        state.error_title = strdup (title);
        state.error_message = strdup (message);
    }
}


void snepulator_render_error ()
{
    static bool first = true;

    if (first)
    {
        first = false;
        ImGui::OpenPopup (state.error_title);
    }

    if (ImGui::BeginPopupModal (state.error_title, NULL, ImGuiWindowFlags_AlwaysAutoResize |
                                                         ImGuiWindowFlags_NoScrollbar))
    {
        ImGui::Text ("%s", state.error_message);

        ImGui::Spacing ();
        ImGui::SameLine (ImGui::GetContentRegionAvail().x + 16 - 128);
        if (ImGui::Button ("Close", ImVec2 (120,0))) {
            snepulator_clear_video ();
            ImGui::CloseCurrentPopup ();

            /* Reset the error popup */
            free (state.error_title);
            state.error_title = NULL;
            free (state.error_message);
            state.error_message = NULL;
            first = true;

            /* Return to the logo screen */
            state.run = RUN_STATE_INIT;
            snepulator_rom_set (NULL);
        }
        ImGui::EndPopup ();
    }
}


/*
 * Audio callback wrapper.
 *
 * Called assuming four bytes per sample.
 * 16 bits each for the left and right channel.
 */
void snepulator_audio_callback (void *userdata, uint8_t *stream, int len)
{
    uint32_t audio_frames = len / 4;
    int16_t *sample_stream = (int16_t *) stream;
    uint32_t sample_index = 0;

    if (state.audio_callback != NULL && state.run == RUN_STATE_RUNNING)
    {
        /* Process audio in blocks of up to 512 frames */
        while (audio_frames)
        {
            uint32_t block_frames = MIN (audio_frames, 512);
            memset (state.audio_buffer, 0, sizeof (state.audio_buffer));

            state.audio_callback (state.console_context, state.audio_buffer, block_frames);

            for (uint32_t i = 0; i < block_frames * 2; i++)
            {
                /* Range limit to avoid integer wrap-around */
                sample_stream [sample_index++] = CLAMP (-32768, state.audio_buffer [i], 32767);
            }
            audio_frames -= block_frames;
        }
    }
    else
    {
        memset (stream, 0, len);
    }
}


/*
 * Callback made regularly to keep the emulation ticking.
 *
 * This should keep time passing and audio generated smoothly; even when the
 * GUI is busy with things like window resizing or controller detection.
 */
uint32_t emulation_callback (uint32_t interval, void *param)
{
    if (state.run == RUN_STATE_EXIT)
    {
        return 0;
    }

    /* Work out how much time to emulate. */
    uint64_t run_time = util_get_ticks_us ();
    uint64_t time_us = run_time - state.run_timer;
    state.run_timer = run_time;

    /* If we miss a large amount of time, the host may have
     * been put into standby mode and then woken up. */
    if (time_us > 2000000)
    {
        time_us = 1000;
    }

    /* Convert time into cycles. */
    state.micro_clocks += time_us * state.clock_rate;
    uint64_t clocks_to_run = state.micro_clocks / 1000000;
    state.micro_clocks -= clocks_to_run * 1000000;

    snepulator_run (clocks_to_run);

    return interval;
}


/*
 * Toggle between full-screen and windowed.
 */
void toggle_fullscreen (void)
{
    static bool fullscreen = false;

    fullscreen = !fullscreen;

    SDL_SetWindowFullscreen (window, fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
}


/*
 * Main GUI loop.
 */
int main_loop (void)
{
    /* Create the active_area texture, initialise with an empty image */
    glGenTextures (1, &active_area_texture);
    glBindTexture (GL_TEXTURE_2D, active_area_texture);
    glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D (GL_TEXTURE_2D, 0, GL_RGB, 256, 192, 0, GL_RGB, GL_FLOAT, NULL);

    /* Create the backdrop texture,
     * Each pixel in the backdrop texture represents a line of backdrop colour.
     * GL_TEXTURE_1D was initially tried, but did not appear to work, so a
     * one-line texture is used instead. */
    glGenTextures (1, &backdrop_texture);
    glBindTexture (GL_TEXTURE_2D, backdrop_texture);
    glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D (GL_TEXTURE_2D, 0, GL_RGB, 192, 1, 0, GL_RGB, GL_FLOAT, NULL);

    /* TODO: Should the above be simplified or moved? The shader is not yet loaded and the
     *       two textures are each assigned to different texture units, so the initial black
     *       texture may not be applied correctly. The shader itself implements its own clamping
     *       and uses texelFetch, so setting GL_NEAREST and GL_CLAMP_TO_EDGE may be redundant. */

    /* Set up the GLSL shaders */
    snepulator_clear_video ();
    snepulator_shader_setup ();

    /* Main loop */
    while (state.run != RUN_STATE_EXIT)
    {
        /* Process user-input */
        SDL_GetWindowSize (window, &state.host_width, &state.host_height);
        SDL_Event event;

        if (state.host_width < 768)
        {
            /* Standard font */
            ImGui::GetIO ().FontGlobalScale = 0.5;
        }
        else
        {
            /* Pixel-doubled font */
            ImGui::GetIO ().FontGlobalScale = 1.0;
        }

        /* Issue: SDL_PollEvent can take over 400 ms when attaching a
         * gamepad, but also needs to be called from the main thread. */
        while (SDL_PollEvent (&event))
        {
            /* F9 to take a screenshot */
            if (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_F9)
            {
                util_take_screenshot ();
            }

            /* F10 to single-step frames */
            if (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_F10)
            {
                if (state.run == RUN_STATE_RUNNING || state.run == RUN_STATE_PAUSED || state.run == RUN_STATE_WAIT)
                {
                    state.step_single_frame = true;
                    state.run = RUN_STATE_RUNNING;
                }
                continue;
            }

            /* Alt+Enter or F11 shortcuts for full-screen */
            if ((event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_F11) ||
                (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_RETURN && (SDL_GetModState () & KMOD_ALT)))
            {
                toggle_fullscreen ();
                continue;
            }

            /* Escape or right-control release mouse capture */
            if ((event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_ESCAPE) ||
                (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_RCTRL))
            {
                if (SDL_GetRelativeMouseMode ())
                {
                    SDL_SetRelativeMouseMode (SDL_FALSE);
                }
                state.capture_mouse = false;
            }

            ImGui_ImplSDL2_ProcessEvent (&event);

            if (event.type == SDL_QUIT)
            {
                state.run = RUN_STATE_EXIT;
            }

            /* Allow ROM files to be dropped onto the Snepulator window */
            if (event.type == SDL_DROPFILE && event.drop.file != NULL)
            {
                snepulator_rom_set (event.drop.file);
                SDL_free (event.drop.file);
            }

            /* Use mouse motion to show / hide the menubar,
             * except when the mouse is captured (trackball / paddle) */
            if (event.type == SDL_MOUSEMOTION && !state.capture_mouse)
            {
                state.mouse_time = util_get_ticks ();
                state.show_gui = true;
                SDL_ShowCursor (SDL_ENABLE);
            }

            /* Device change */
            else if (event.type == SDL_JOYDEVICEADDED || event.type == SDL_JOYDEVICEREMOVED)
            {
                /* If a player's joystick has been disconnected, pause the game */
                if (event.type == SDL_JOYDEVICEREMOVED && gamepad_joystick_user_count (event.jdevice.which) != 0)
                {
                    snepulator_pause_set (true);
                }

                gamepad_list_update ();
            }

            gamepad_sdl_process_event (&event);
        }

        /* Animate the pause screen. */
        if (state.run == RUN_STATE_PAUSED)
        {
            snepulator_pause_animate ();
        }

        /* Advance to the next frame generated by the console */
        Video_Frame *frame = snepulator_get_next_frame ();

        /* Scale the image to a multiple of console resolution */
        float par = state.video_par * frame->par_adjust;
        state.video_scale = ((float) state.host_width / (frame->width * par)) < ((float) state.host_height / frame->height) ?
                            ((float) state.host_width / (frame->width * par)) : ((float) state.host_height / frame->height);
        if (state.integer_scaling)
        {
            /* Special case for interlaced mode: Snap to an integer scale of the non-interlaced
             * resolution so that interlaced scenes don't resize down */
            if (frame->par_adjust >= 2.0)
            {
                state.video_scale = floorf (state.video_scale * 2.0) * 0.5;
            }
            else
            {
                state.video_scale = floorf (state.video_scale);
            }
        }
        state.video_scale = fmaxf (1.0, state.video_scale);

        /* Start the Dear ImGui frame. */
        ImGui_ImplOpenGL3_NewFrame ();
        ImGui_ImplSDL2_NewFrame ();
        ImGui::NewFrame ();

        if (state.show_gui)
        {
            snepulator_render_menubar ();

            if (open_modal_create)
            {
                open_modal_create = false;
                ImGui::OpenPopup (open_state.title);
            }
            if (input_modal_create)
            {
                input_modal_create = false;
                config_capture_events = true;
                input_start ();
                ImGui::OpenPopup ("Configure device...");
            }

            ImGui::PushStyleVar (ImGuiStyleVar_WindowBorderSize, 1.0);
            snepulator_open_modal_render ();
            snepulator_input_modal_render ();
            ImGui::PopStyleVar ();

            if (state.error_title != NULL)
            {
                snepulator_render_error ();
            }
        }

        /* Hide the GUI and cursor if the mouse is not being moved. */
        if (util_get_ticks () > (state.mouse_time + 3000))
        {
            if (state.run == RUN_STATE_RUNNING)
            {
                state.show_gui = false;
                SDL_ShowCursor (SDL_DISABLE);
            }
        }

        /* Keep track of when ImGui wants the mouse input */
        state.cursor_in_gui = ImGui::GetIO ().WantCaptureMouse;

        /* Video-out display area. */
        ImGui::PushStyleVar (ImGuiStyleVar_WindowPadding, ImVec2 (0.0, 0.0));
        ImGui::PushStyleColor (ImGuiCol_WindowBg, ImVec4 (0.0f, 0.0f, 0.0f, 0.0f));
        ImGui::SetNextWindowPos (ImVec2 (0, 0));
        ImGui::SetNextWindowSize (ImVec2 (state.host_width, state.host_height));
        ImGui::Begin ("VDP Output", NULL, ImGuiWindowFlags_NoTitleBar |
                                          ImGuiWindowFlags_NoResize |
                                          ImGuiWindowFlags_NoScrollbar |
                                          ImGuiWindowFlags_NoInputs |
                                          ImGuiWindowFlags_NoSavedSettings |
                                          ImGuiWindowFlags_NoFocusOnAppearing |
                                          ImGuiWindowFlags_NoBringToFrontOnFocus);

        ImGui::Text ("This text should not be visible.");
        ImDrawList* draw_list = ImGui::GetWindowDrawList();
        draw_list->AddCallback (snepulator_shader_callback, NULL);

        ImGui::End ();
        ImGui::PopStyleColor (1);
        ImGui::PopStyleVar ();


        /* Rendering */
        ImGui::Render ();
        glViewport (0, 0, (int)ImGui::GetIO ().DisplaySize.x, (int)ImGui::GetIO ().DisplaySize.y);
        glClearColor (0.0, 0.0, 0.0, 0.0);
        glClear (GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData (ImGui::GetDrawData ());
        SDL_GL_SwapWindow (window);

#ifdef DEVELOPER_BUILD
        /* Update statistics (rolling average) */
        static uint64_t host_previous_completion_time = 0;
        static uint64_t host_current_time = 0;
        host_current_time = util_get_ticks_us ();
        if (host_previous_completion_time)
        {
            state.host_framerate *= 0.98;
            state.host_framerate += 0.02 * (1000000.0 / (host_current_time - host_previous_completion_time));
        }
        host_previous_completion_time = host_current_time;
#endif
    }

    glDeleteTextures (1, &active_area_texture);
    glDeleteTextures (1, &backdrop_texture);

    return 0;
}


/*
 * Initial text sent to stdout when starting.
 */
static void about (void)
{
    char sdl_version [16] = { };
    SDL_version sdl_v;

    SDL_GetVersion (&sdl_v);
    snprintf (sdl_version, 15, "%d.%d.%d", sdl_v.major, sdl_v.minor, sdl_v.patch);

    printf ("────────────────────────────────────╮\n");
    printf (" Snepulator, the emulator with mow! │\n");
    printf (" Version %-20s       │\n", BUILD_TAG);
    printf (" Built on %-10s                │\n", BUILD_DATE);
    printf (" ImGui version: %-9s           │\n", IMGUI_VERSION);
    printf (" SDL Version %-10s             │\n", sdl_version);
    printf ("────────────────────────────────────╯\n\n");
}


/*
 * If an SDL audio device is open, close it.
 */
SDL_AudioDeviceID audio_device_id = 0;
void snepulator_audio_device_close ()
{
    if (audio_device_id > 0)
    {
        SDL_CloseAudioDevice (audio_device_id);
    }
    audio_device_id = 0;
}


/*
 * Open an SDL audio device.
 */
void snepulator_audio_device_open (const char *device)
{
    SDL_AudioSpec desired_audiospec = { };

    /* First, close any previous audio device */
    snepulator_audio_device_close ();

    desired_audiospec.freq = 48000;
    desired_audiospec.format = AUDIO_S16LSB;
    desired_audiospec.channels = 2;
    desired_audiospec.samples = 512;
    desired_audiospec.callback = snepulator_audio_callback;

    audio_device_id = SDL_OpenAudioDevice (device, 0, &desired_audiospec, NULL, 0);
    SDL_PauseAudioDevice (audio_device_id, 0);
}


/*
 * Entry point.
 */
int main (int argc, char **argv)
{
    about ();

    /* Initialise Snepulator state */
    memset (&state, 0, sizeof (state));
    state.show_gui = true;
    state.video_3d_mode = VIDEO_3D_RED_CYAN;
    state.video_3d_saturation = 0.25;

    for (uint32_t i = 0; i < VIDEO_RING_SIZE; i++)
    {
        state.video_ring [i].width = 256;
        state.video_ring [i].height = 192;
    }

    /* Parse all CLI arguments */
    const char *arg_filename = NULL;
    while (*(++argv))
    {
        if (!arg_filename)
        {
            /* ROM to load */
            arg_filename = *(argv);
        }
        else
        {
            /* Display usage */
            fprintf (stdout, "Usage: Snepulator [rom.sms]\n");
            return EXIT_FAILURE;
        }
    }

    /* Import configuration */
    if (snepulator_config_import () == -1)
    {
        return EXIT_FAILURE;
    }

#ifdef TARGET_WINDOWS
    /* If we don't claim DPI-awareness, then Windows will blurry-scale the window :( */
    SetProcessDPIAware ();
#endif

    /* Initialise SDL */
    if (SDL_Init (SDL_INIT_TIMER | SDL_INIT_AUDIO | SDL_INIT_VIDEO |
                  SDL_INIT_EVENTS | SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER) == -1)
    {
        snepulator_error ("SDL Error", SDL_GetError ());
        return EXIT_FAILURE;
    }

    SDL_SetHint (SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_SetHint (SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");

    /* Create a window */
    /* For now, lets assume Master System resolution.
     * 256 × 192, with 16 pixels for left/right border, and 32 pixels for top/bottom border */
    SDL_GL_SetAttribute (SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
    SDL_GL_SetAttribute (SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute (SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute (SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute (SDL_GL_STENCIL_SIZE, 8); /* Do we need this? */
    SDL_GL_SetAttribute (SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute (SDL_GL_CONTEXT_MINOR_VERSION, 2);

    Console console = CONSOLE_NONE;
    if (arg_filename)
    {
        console = snepulator_select_console_for_rom (arg_filename);
    }

    uint32_t window_width = 0;
    uint32_t window_height= 0;

    /* Window size starts at three times the console native resolution with 8 pixels of border */
    switch (console)
    {
        case CONSOLE_MEGA_DRIVE:
            window_width = (320 + 8) * 3 * state.video_par;
            window_height = (224 + 8) * 3;
            break;
        case CONSOLE_MASTER_SYSTEM:
            window_width = (256 + 8) * 3 * state.video_par;
            window_height = 224 * 3; /* Allow for SMS2 high resolution mode */
            break;
        case CONSOLE_SG_1000:
        case CONSOLE_COLECOVISION:
        default:
            window_width =  (256 + 8) * 3 * state.video_par;
            window_height = (192 + 8) * 3;
            break;
    }

    window = SDL_CreateWindow ("Snepulator", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                               window_width, window_height,
                               SDL_WINDOW_RESIZABLE | SDL_WINDOW_OPENGL);
    if (window == NULL)
    {
        snepulator_error ("SDL Error", SDL_GetError ());
        SDL_Quit ();
        return EXIT_FAILURE;
    }

    glcontext = SDL_GL_CreateContext (window);
    if (glcontext == NULL)
    {
        snepulator_error ("SDL Error", SDL_GetError ());
        SDL_Quit ();
        return EXIT_FAILURE;
    }
    SDL_GL_MakeCurrent (window, glcontext);
    SDL_GL_SetSwapInterval (1);

    /* GL Loader */
    if (gl3wInit () != 0)
    {
        snepulator_error ("GL Error", "gl3wInit () fails");
        SDL_Quit ();
        return EXIT_FAILURE;
    }

    /* Set the icon for non-Windows targets */
#ifndef TARGET_WINDOWS
    SDL_Surface *icon = SDL_CreateRGBSurfaceFrom ((void *) snepulator_icon.pixel_data, snepulator_icon.width, snepulator_icon.height,
                                                  snepulator_icon.bytes_per_pixel * 8, snepulator_icon.bytes_per_pixel * snepulator_icon.width,
                                                  0xff << 0, 0xff << 8, 0xff << 16, 0xff << 24);
    if (icon == NULL)
    {
        snepulator_error ("SDL Error", SDL_GetError ());
        SDL_Quit ();
        return EXIT_FAILURE;
    }
    SDL_SetWindowIcon (window, icon);
    SDL_FreeSurface (icon);
#endif

    /* Initialise mutexes */
    pthread_mutex_init (&state.run_mutex, NULL);
    pthread_mutex_init (&state.video_mutex, NULL);

    /* Initialise timers */
    util_ticks_init ();

    /* Setup ImGui binding */
    ImGui::CreateContext ();
    ImGui::GetIO ().IniFilename = NULL;
    ImGui_ImplSDL2_InitForOpenGL (window, glcontext);
    ImGui_ImplOpenGL3_Init ("#version 330 core");

    /* Double font size to allow both 1× and 2× size to appear crisp. */
    ImFontConfig font_config = { };
    font_config.SizePixels = 13 * 2;
    font = ImGui::GetIO ().Fonts->AddFontDefault (&font_config);
    ImGui::GetIO ().FontGlobalScale = 0.5;

    /* Style */
    ImGui::PushStyleColor (ImGuiCol_MenuBarBg,      ImVec4 (0.4, 0.0, 0.0, 1.0));
    ImGui::PushStyleColor (ImGuiCol_TextDisabled,   ImVec4 (0.6, 0.0, 0.0, 1.0)); /* Used for menubar hints */
    ImGui::PushStyleColor (ImGuiCol_TitleBgActive,  ImVec4 (0.5, 0.0, 0.0, 1.0));
    ImGui::PushStyleColor (ImGuiCol_PopupBg,        ImVec4 (0.2, 0.0, 0.0, 1.0));
    ImGui::PushStyleColor (ImGuiCol_Header,         ImVec4 (0.6, 0.0, 0.0, 1.0));
    ImGui::PushStyleColor (ImGuiCol_HeaderHovered,  ImVec4 (0.8, 0.0, 0.0, 1.0));
    ImGui::PushStyleColor (ImGuiCol_ScrollbarBg,    ImVec4 (0.1, 0.0, 0.0, 1.0));
    ImGui::PushStyleColor (ImGuiCol_ScrollbarGrab,  ImVec4 (0.5, 0.0, 0.0, 1.0));
    ImGui::PushStyleColor (ImGuiCol_ScrollbarGrabHovered, ImVec4 (0.8, 0.0, 0.0, 1.0));
    ImGui::PushStyleColor (ImGuiCol_ScrollbarGrabActive,  ImVec4 (0.9, 0.0, 0.0, 1.0));
    ImGui::PushStyleColor (ImGuiCol_Button,         ImVec4 (0.5, 0.0, 0.0, 1.0));
    ImGui::PushStyleColor (ImGuiCol_ButtonHovered,  ImVec4 (0.8, 0.0, 0.0, 1.0));
    ImGui::PushStyleColor (ImGuiCol_ButtonActive,   ImVec4 (0.9, 0.0, 0.0, 1.0));
    ImGui::PushStyleColor (ImGuiCol_FrameBg,        ImVec4 (0.3, 0.0, 0.0, 1.0));
    ImGui::PushStyleColor (ImGuiCol_FrameBgHovered, ImVec4 (0.4, 0.0, 0.0, 1.0));
    ImGui::PushStyleColor (ImGuiCol_FrameBgActive,  ImVec4 (0.4, 0.0, 0.0, 1.0));
    ImGui::PushStyleColor (ImGuiCol_Tab,            ImVec4 (0.4, 0.0, 0.0, 1.0));
    ImGui::PushStyleColor (ImGuiCol_TabHovered,     ImVec4 (0.8, 0.0, 0.0, 1.0));
    ImGui::PushStyleColor (ImGuiCol_TabActive,      ImVec4 (0.7, 0.0, 0.0, 1.0));
    ImGui::PushStyleColor (ImGuiCol_SliderGrab,     ImVec4 (0.7, 0.0, 0.0, 1.0));
    ImGui::PushStyleColor (ImGuiCol_SliderGrabActive, ImVec4 (0.9, 0.0, 0.0, 1.0));
    ImGui::PushStyleColor (ImGuiCol_ModalWindowDimBg, ImVec4 (0.0, 0.0, 0.0, 0.6));
    ImGui::PushStyleColor (ImGuiCol_Border,         ImVec4 (0.4, 0.0, 0.0, 1.0));
    ImGui::PushStyleColor (ImGuiCol_CheckMark,      ImVec4 (1.0, 1.0, 1.0, 1.0));
    ImGui::PushStyleVar (ImGuiStyleVar_WindowRounding, 4.0);
    ImGui::PushStyleVar (ImGuiStyleVar_WindowBorderSize, 0.0);

    /* Open the default audio device */
    snepulator_audio_device_open (NULL);

    /* Initialise gamepad support */
    gamepad_sdl_init ();
    gamepad_init ();

    /* Start emulation, or the logo animation */
    snepulator_rom_set (arg_filename);
    SDL_TimerID emulation_timer = SDL_AddTimer (1, emulation_callback, NULL);

    /* Run the main loop until the user quits. */
    main_loop ();

    /* Tidy up */
    SDL_RemoveTimer (emulation_timer);
    snepulator_reset ();

    if (state.error_title)
    {
        free (state.error_title);
        free (state.error_message);
    }

    snepulator_audio_device_close ();

    ImGui_ImplOpenGL3_Shutdown ();
    ImGui_ImplSDL2_Shutdown ();
    ImGui::DestroyContext ();

    SDL_GL_DeleteContext (glcontext);
    SDL_DestroyWindow (window);
    SDL_Quit ();

    return EXIT_SUCCESS;
}
