/* A minimal Libretro core that stands in for a real core in the tests: it
 * feeds one video frame and one audio batch per retro_run, keeps a counter
 * in SAVE_RAM, alternates the two rumble motors, and makes the same optional
 * environment requests a real core makes (frame duping, system directory).
 * It reads the ROM from game.path (the conformant path-only mode) and
 * accepts any non-empty file, so the tests need no real ROM content. */

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include <vulkan/vulkan.h>

#include <libretro.h>
#include <libretro_vulkan.h>

#define VIDEO_WIDTH 320
#define VIDEO_HEIGHT 240
/* 0RGB1555, the format the core declares: 2 bytes per pixel, so the pitch
   Libretro asks for is in bytes, not in pixels. */
#define VIDEO_PITCH (VIDEO_WIDTH * sizeof(uint16_t))
#define VIDEO_FPS 60
#define AUDIO_RATE 48000
/* Audio frames fed per retro_run: AUDIO_RATE / VIDEO_FPS. */
#define AUDIO_FRAMES_PER_RUN 800
#define SAVE_SIZE 32
#define BIOS_FILE "sample.bios"
#define DUMMY_STATE_SIZE 48

static retro_environment_t environment;
static retro_video_refresh_t video_refresh;
static retro_audio_sample_t audio_sample;
static retro_audio_sample_batch_t audio_sample_batch;
static retro_input_poll_t input_poll;
static retro_input_state_t input_state;
/* Last pointer the frontend reported: a suite checks it through the state. */
static int16_t pointer_x;
static int16_t pointer_y;
static bool pointer_pressed;
/* Last light gun the frontend reported, with the buttons packed in the
 * protocol's flag order so a suite reads it back from the state. */
static int16_t lightgun_x;
static int16_t lightgun_y;
static uint32_t lightgun_flags;
/* The light gun flag bits, in the order the frontends pack them; the suites
 * compare the state, so a drift here shows up loudly. */
enum {
  GUN_OFFSCREEN = 1u << 0,
  GUN_TRIGGER = 1u << 1,
  GUN_RELOAD = 1u << 2,
  GUN_AUX_A = 1u << 3,
  GUN_AUX_B = 1u << 4,
  GUN_START = 1u << 5,
  GUN_SELECT = 1u << 6,
  GUN_DPAD_UP = 1u << 7,
  GUN_DPAD_DOWN = 1u << 8,
  GUN_DPAD_LEFT = 1u << 9,
  GUN_DPAD_RIGHT = 1u << 10,
  GUN_AUX_C = 1u << 11,
};

/* Whether the core asks for the content path only (the default) or for the
 * bytes in retro_game_info.data. DUMMY_NEED_FULLPATH=0 flips it, so a suite
 * covers the in-memory branch both retro_load_game and the disk swap take. */
static bool need_fullpath_mode = true;

/* The device each port announced through retro_set_controller_port_device: a
 * core polls a device on a port only when the frontend wired it there. */
static unsigned port_device[4];

/* The disc tray the frontend swaps through the disk-control interface. */
static char disk_path[4096];
static bool disk_ejected;
static unsigned disk_index;
static unsigned disk_count = 2; /* a two-disc set: the index can move */
/* bit 0 ejected, 1 saw eject(true), 2 saw a replace, 3 closed after one. */
static uint32_t disk_flags;
static uint32_t disk_hash;
/* Set once so the next ejection is refused, the way a console that will not
 * open its tray until the disc stops spinning refuses it. */
static bool refuse_eject_once;
/* Which disk-control interface retro_init installed: the extended one when
 * the frontend reported a version that supports it, the classic one
 * otherwise. A suite reads it back from the state, so a frontend that answers
 * only one of them cannot pass both cases. */
static bool disk_ext_installed;

static bool dummy_disk_set_eject_state(bool ejected) {
  if (ejected && refuse_eject_once) {
    refuse_eject_once = false;
    return false;
  }
  if (ejected)
    disk_flags |= 1u << 1;
  else if (disk_flags & (1u << 2))
    disk_flags |= 1u << 3;
  disk_ejected = ejected;
  if (ejected)
    disk_flags |= 1u << 0;
  else
    disk_flags &= ~(1u << 0);
  return true;
}

static bool dummy_disk_get_eject_state(void) {
  return disk_ejected;
}

static unsigned dummy_disk_get_image_index(void) {
  return disk_index;
}

static bool dummy_disk_set_image_index(unsigned index) {
  /* Only an open tray takes a disk, and an index at or past the last image is
     how the interface says "take the disk out": the drive keeps that index,
     so get_image_index() reports no image, exactly as libretro defines it. */
  if (!disk_ejected || index > disk_count)
    return false;
  disk_index = index;
  return true;
}

static unsigned dummy_disk_get_num_images(void) {
  return disk_count;
}

static bool dummy_disk_replace_image_index(unsigned index,
                                           const struct retro_game_info *info) {
  /* "Virtual disk tray must be ejected when calling this": a frontend that
     replaces an image with the tray closed gets a refusal, like a real core. */
  if (!disk_ejected || index >= disk_count)
    return false;
  if (!info || !info->path)
    return false;
  /* A core that declares no need_fullpath receives the content in memory,
     exactly as it does for retro_load_game: a swap that sends only the path is
     refused here. */
  if (!need_fullpath_mode && (!info->data || info->size == 0))
    return false;
  disk_flags |= 1u << 2;
  char staged_path[sizeof(disk_path)];
  if (snprintf(staged_path, sizeof(staged_path), "%s", info->path) >= (int)sizeof(staged_path))
    return false;
  memcpy(disk_path, staged_path, sizeof(disk_path));
  uint32_t hash = 2166136261u;
  for (const char *c = disk_path; *c; ++c) {
    hash ^= (uint8_t)*c;
    hash *= 16777619u;
  }
  disk_hash = hash;
  disk_index = index;
  return true;
}

static bool dummy_disk_add_image_index(void) {
  if (disk_count >= 8)
    return false;
  disk_count++;
  return true;
}

static struct retro_disk_control_callback dummy_disk_control = {
  dummy_disk_set_eject_state,
  dummy_disk_get_eject_state,
  dummy_disk_get_image_index,
  dummy_disk_set_image_index,
  dummy_disk_get_num_images,
  dummy_disk_replace_image_index,
  dummy_disk_add_image_index,
};
/* The same tray through the extended interface, which adds image paths and
 * labels. A core that asks the frontend for its disk-control version picks
 * this one when the answer is at least 1; DUMMY_DISK_INTERFACE=plain keeps
 * the older interface so a suite covers both branches. */
static struct retro_disk_control_ext_callback dummy_disk_control_ext = {
  dummy_disk_set_eject_state,
  dummy_disk_get_eject_state,
  dummy_disk_get_image_index,
  dummy_disk_set_image_index,
  dummy_disk_get_num_images,
  dummy_disk_replace_image_index,
  dummy_disk_add_image_index,
  NULL,
  NULL,
  NULL,
};

static bool can_dupe;
static struct retro_log_callback log_cb;
static struct retro_rumble_interface rumble;
static uint8_t save_ram[SAVE_SIZE];
static uint64_t run_frames;
/* True while retro_load_game runs: the device factory reports whether the
 * frontend built the device during the load (the bug this stands in for) or
 * after it returned (what the frontend must do). */
static bool in_load_game;
/* Audio from the core's own thread: libretro cores may push samples from a
 * thread they create, where the frontend's thread-local session is unset. */
static bool audio_thread_mode;
static bool audio_thread_started;
static _Atomic bool audio_thread_stop;
static pthread_t audio_thread;

static void log_info(const char *message) {
  if (log_cb.log)
    log_cb.log(RETRO_LOG_INFO, "%s", message);
}


void retro_set_environment(retro_environment_t cb) {
  environment = cb;
}

void retro_set_video_refresh(retro_video_refresh_t cb) {
  video_refresh = cb;
}
void retro_set_audio_sample(retro_audio_sample_t cb) {
  audio_sample = cb;
}

void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) {
  audio_sample_batch = cb;
}

void retro_set_input_poll(retro_input_poll_t cb) {
  input_poll = cb;
}

void retro_set_input_state(retro_input_state_t cb) {
  input_state = cb;
}

void retro_init(void) {
  /* A fresh core starts with no port wired: the frontend announces each one. */
  for (unsigned port = 0; port < 4; port++)
    port_device[port] = 0;
  unsigned pixel_format = RETRO_PIXEL_FORMAT_0RGB1555;
  environment(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &pixel_format);
  /* The devices this port accepts: a menu can offer exactly this list. */
  static const struct retro_controller_description dummy_types[] = {
    { "Pad", RETRO_DEVICE_JOYPAD },
    { "Gun", RETRO_DEVICE_LIGHTGUN },
    { NULL, 0 },
  };
  static const struct retro_controller_info dummy_ports[] = {
    { dummy_types, 2 }, { dummy_types, 2 }, { dummy_types, 2 }, { dummy_types, 2 },
    { NULL, 0 },
  };
  environment(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO, (void *)dummy_ports);
  /* A disc tray both frontends can open, swap and close. A core asks the
     frontend how new its disk-control interface is and installs the extended
     one when the answer allows it; DUMMY_DISK_INTERFACE=plain pins the older
     interface so a suite covers both branches, which the frontends must
     answer identically. */
  disk_ejected = false;
  disk_flags = 0;
  disk_hash = 0;
  disk_count = 2;
  disk_index = 0;
  const char *disk_interface = getenv("DUMMY_DISK_INTERFACE");
  const bool no_disk = disk_interface && 0 == strcmp(disk_interface, "none");
  const bool force_plain = disk_interface && 0 == strcmp(disk_interface, "plain");
  /* "refuse-eject" installs the interface like the default mode and refuses the
     first ejection, so a suite reaches the frontend's failure path. */
  refuse_eject_once = disk_interface && 0 == strcmp(disk_interface, "refuse-eject");
  disk_ext_installed = false;
  if (!no_disk) {
    unsigned disk_version = 0;
    /* A core asks how new the frontend's interface is and falls back to the
       classic one when the extended install is refused, like a real core. */
    if (!force_plain && environment(RETRO_ENVIRONMENT_GET_DISK_CONTROL_INTERFACE_VERSION, &disk_version) &&
        disk_version >= 1 &&
        environment(RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE,
                    (void *)&dummy_disk_control_ext)) {
      disk_ext_installed = true;
    } else {
      environment(RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE,
                  (void *)&dummy_disk_control);
    }
  }
  /* The option definitions the tests read back: a numeric value with a
     human label, which is what a v2 core publishes. */
  unsigned options_version = 0;
  if (environment(RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION, &options_version) &&
      options_version >= 2) {
    static struct retro_core_option_v2_category categories[] = {
      { "core", "Core", "Core system settings." },
      { "graphics", "Graphics > Hardware", "Graphics hardware settings." },
      { NULL, NULL, NULL }
    };
    static struct retro_core_option_v2_definition definitions[] = {
      /* desc is the standalone name, desc_categorized the short one a menu
         shows inside its category: a grouped menu should see "Language". */
      { "dummy_language", "System Language", "Language",
        "Set the system language.", NULL, "core",
        { { "1", "English" }, { "0", "Japanese" }, { "2", "German" },
          { NULL, NULL } },
        "1" },
      { "dummy_renderer", "Video Renderer", "Renderer", "Pick the renderer.",
        NULL, "graphics",
        { { "hardware", "Hardware" }, { "software", "Software" },
          { NULL, NULL } },
        "hardware" },
      /* No category: libretro says desc wins even with desc_categorized set,
         so this option must keep its standalone name. */
      { "dummy_cursor", "Cursor Visible", "Cursor", "Show the pointer.",
        NULL, NULL,
        { { "on", "On" }, { "off", "Off" }, { NULL, NULL } },
        "on" },
      /* A category the core never declares: the menu shows the key rather
         than dropping the option. */
      { "dummy_overclock", "CPU Overclock", "Overclock", "Raise the clock.",
        NULL, "unlisted",
        { { "off", "Off" }, { "on", "On" }, { NULL, NULL } },
        "off" },
      { NULL, NULL, NULL, NULL, NULL, NULL, { { NULL, NULL } }, NULL }
    };
    struct retro_core_options_v2 options = { categories, definitions };
    environment(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2, &options);
  }
  environment(RETRO_ENVIRONMENT_GET_CAN_DUPE, &can_dupe);
  environment(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log_cb);
  if (environment(RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE, &rumble) &&
      rumble.set_rumble_state)
    log_info("rumble interface taken");
  uint64_t quirks = 0;
  if (environment(RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS, &quirks))
    log_info("serialization quirks acknowledged");
}

void retro_deinit(void) {
}

void retro_get_system_info(struct retro_system_info *info) {
  info->library_name = "Dummy";
  info->library_version = "1";
  const char *fullpath_env = getenv("DUMMY_NEED_FULLPATH");
  need_fullpath_mode = !(fullpath_env && 0 == strcmp(fullpath_env, "0"));
  info->need_fullpath = need_fullpath_mode ? 1 : 0;
  info->valid_extensions = "dmy";
}

void retro_get_system_av_info(struct retro_system_av_info *info) {
  info->geometry.base_width = VIDEO_WIDTH;
  info->geometry.base_height = VIDEO_HEIGHT;
  info->geometry.max_width = VIDEO_WIDTH;
  info->geometry.max_height = VIDEO_HEIGHT;
  info->timing.fps = (double)VIDEO_FPS;
  info->timing.sample_rate = (double)AUDIO_RATE;
}

/* A core that wants hardware rendering may ask for it before it hands the
 * frontend its negotiation interface, which is the order mupen64plus_next
 * uses. Record both answers in the log so the harness can assert that the
 * frontend accepts the request in that order: refusing it made every Vulkan
 * core look unsupported. The stub factory fails on purpose, so the test
 * needs no Vulkan device. */
static bool dummy_create_device(struct retro_vulkan_context *frontend_context,
                                VkInstance instance, VkPhysicalDevice gpu,
                                VkSurfaceKHR surface, PFN_vkGetInstanceProcAddr get_instance_proc_addr,
                                const char **required_device_extensions,
                                unsigned num_required_device_extensions,
                                const char **required_device_layers,
                                unsigned num_required_device_layers,
                                const VkPhysicalDeviceFeatures *required_features) {
  (void)frontend_context;
  (void)instance;
  (void)gpu;
  (void)get_instance_proc_addr;
  (void)required_device_extensions;
  (void)num_required_device_extensions;
  (void)required_device_layers;
  (void)num_required_device_layers;
  (void)required_features;
  if (log_cb.log) {
    char message[96];
    snprintf(message, sizeof(message), "dummy: create_device during_load=%d surface=%d",
             in_load_game ? 1 : 0, surface != VK_NULL_HANDLE ? 1 : 0);
    log_cb.log(RETRO_LOG_INFO, "%s", message);
  }
  return false;
}

static void dummy_context_reset(void) {
  const struct retro_hw_render_interface *interface = NULL;
  const bool available =
      environment(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, (void **)&interface);
  if (log_cb.log) {
    char message[96];
    snprintf(message, sizeof(message), "dummy: context reset interface=%d",
             available && interface ? 1 : 0);
    log_cb.log(RETRO_LOG_INFO, "%s", message);
  }
}

static void dummy_context_destroy(void) {
  const char *hang = getenv("DUMMY_HANG_CONTEXT_DESTROY");
  if (hang && *hang && hang[0] != '0') {
    log_info("dummy: context destroy hanging");
    for (;;) {
      struct timespec pause = {1, 0};
      nanosleep(&pause, NULL);
    }
  }
  log_info("dummy: context destroy");
}

static void request_hw_render_before_negotiation(void) {
  struct retro_hw_render_callback hw;
  memset(&hw, 0, sizeof(hw));
  hw.context_type = RETRO_HW_CONTEXT_VULKAN;
  hw.version_major = 1;
  hw.version_minor = 1;
  hw.context_reset = dummy_context_reset;
  hw.context_destroy = dummy_context_destroy;

  struct retro_hw_render_context_negotiation_interface_vulkan negotiation;
  memset(&negotiation, 0, sizeof(negotiation));
  negotiation.interface_type = RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN;
  negotiation.interface_version = RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN_VERSION;
  negotiation.create_device = dummy_create_device;

  bool hw_accepted;
  bool negotiation_accepted;
  hw_accepted = environment(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw);
  negotiation_accepted =
      environment(RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE, &negotiation);
  if (log_cb.log) {
    char message[128];
    snprintf(message, sizeof(message), "hw render first: request=%d negotiation=%d",
             hw_accepted ? 1 : 0, negotiation_accepted ? 1 : 0);
    log_cb.log(RETRO_LOG_INFO, "%s", message);
  }
}


static void *audio_worker(void *unused) {
  (void)unused;
  static int16_t samples[200];
  for (int i = 0; i < 200; i++)
    samples[i] = (int16_t)((i % 2) ? 4096 : -4096);
  /* This line comes from a thread the core created: the frontend has to
   * attribute both the audio and the log to this session. */
  log_info("dummy: audio from worker thread");
  while (!__atomic_load_n(&audio_thread_stop, __ATOMIC_RELAXED)) {
    if (audio_sample_batch)
      audio_sample_batch(samples, 100);
    struct timespec delay = {0, 10 * 1000 * 1000};
    nanosleep(&delay, NULL);
  }
  return NULL;
}

bool retro_load_game(const struct retro_game_info *game) {
  if (!game)
    return false;
  char header[16] = {0};
  size_t header_size = 0;
  if (need_fullpath_mode) {
    if (!game->path)
      return false;
    FILE *file = fopen(game->path, "rb");
    if (!file)
      return false;
    header_size = fread(header, 1, sizeof(header) - 1, file);
    fclose(file);
  } else {
    if (!game->data || game->size == 0)
      return false;
    header_size = game->size < sizeof(header) - 1 ? game->size : sizeof(header) - 1;
    memcpy(header, game->data, header_size);
  }
  audio_thread_mode = header_size >= 12 && 0 == memcmp(header, "audio-thread", 12);

  in_load_game = true;
  request_hw_render_before_negotiation();

  char *system_directory;
  if (environment(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system_directory) &&
      system_directory) {
    char path[4096];
    snprintf(path, sizeof(path), "%s/%s", system_directory, BIOS_FILE);
    struct stat bios;
    if (0 == stat(path, &bios))
      log_info("found BIOS fixture in system directory");
  }
  in_load_game = false;
  log_info("dummy: load returning");
  if (audio_thread_mode) {
    audio_thread_stop = false;
    audio_thread_started = 0 == pthread_create(&audio_thread, NULL, audio_worker, NULL);
  }
  return true;
}

void retro_unload_game(void) {
  if (audio_thread_started) {
    __atomic_store_n(&audio_thread_stop, true, __ATOMIC_RELAXED);
    pthread_join(audio_thread, NULL);
    audio_thread_started = false;
  }
}

/* Some cores keep a port disconnected until the frontend sets its
 * device; the frontend must therefore announce the default gamepad itself. */
void retro_set_controller_port_device(unsigned port, unsigned device) {
  if (port < 4)
    port_device[port] = device;
  if (log_cb.log) {
    char message[80];
    snprintf(message, sizeof(message), "dummy: port %u device %u", port,
             device);
    log_cb.log(RETRO_LOG_INFO, "%s", message);
  }
}

void retro_run(void) {
  static uint16_t frame[VIDEO_WIDTH * VIDEO_HEIGHT];
  if (input_state) {
    pointer_x = input_state(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_X);
    pointer_y = input_state(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_Y);
    pointer_pressed = input_state(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_PRESSED) != 0;
    /* The gun is polled only on a port the frontend wired it to, which is how a
       core learns it has one; a port left on the default pad reports nothing. */
    if (port_device[0] != RETRO_DEVICE_LIGHTGUN) {
      lightgun_x = 0;
      lightgun_y = 0;
      lightgun_flags = 0;
    } else {
      lightgun_x = input_state(0, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_SCREEN_X);
      lightgun_y = input_state(0, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_SCREEN_Y);
      lightgun_flags = 0;
      if (input_state(0, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_IS_OFFSCREEN))
        lightgun_flags |= GUN_OFFSCREEN;
      if (input_state(0, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_TRIGGER))
        lightgun_flags |= GUN_TRIGGER;
      if (input_state(0, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_RELOAD))
        lightgun_flags |= GUN_RELOAD;
      if (input_state(0, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_AUX_A))
        lightgun_flags |= GUN_AUX_A;
      if (input_state(0, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_AUX_B))
        lightgun_flags |= GUN_AUX_B;
      if (input_state(0, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_START))
        lightgun_flags |= GUN_START;
      if (input_state(0, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_SELECT))
        lightgun_flags |= GUN_SELECT;
      if (input_state(0, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_DPAD_UP))
        lightgun_flags |= GUN_DPAD_UP;
      if (input_state(0, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_DPAD_DOWN))
        lightgun_flags |= GUN_DPAD_DOWN;
      if (input_state(0, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_DPAD_LEFT))
        lightgun_flags |= GUN_DPAD_LEFT;
      if (input_state(0, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_DPAD_RIGHT))
        lightgun_flags |= GUN_DPAD_RIGHT;
      if (input_state(0, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_AUX_C))
        lightgun_flags |= GUN_AUX_C;
    }
  }
  static int16_t audio[AUDIO_FRAMES_PER_RUN * 2];
  uint64_t counter;
  memcpy(&counter, save_ram, sizeof(counter));
  /* Alternate the motors every frame, so the frontend has to report strong
     and weak independently: the counter parity makes the order checkable. */
  if (rumble.set_rumble_state) {
    const bool strong_on = (counter & 1u) != 0;
    rumble.set_rumble_state(0, RETRO_RUMBLE_STRONG, strong_on ? 0xFFFF : 0);
    rumble.set_rumble_state(0, RETRO_RUMBLE_WEAK, strong_on ? 0 : 0xFFFF);
  }
  /* The counter rides in the blue bits, so a test can see the frame change
     and a save-state round trip reproduce it. */
  const uint16_t color = (uint16_t)(0x7C00u | (counter & 0x1Fu));
  for (int i = 0; i < VIDEO_WIDTH * VIDEO_HEIGHT; i++)
    frame[i] = color;
  for (int i = 0; i < AUDIO_FRAMES_PER_RUN; i++) {
    audio[i * 2] = (int16_t)(i & 0x7FFF);
    audio[i * 2 + 1] = 0;
  }
  video_refresh(frame, VIDEO_WIDTH, VIDEO_HEIGHT, VIDEO_PITCH);
  /* The worker-thread ROM pushes its audio from another thread; the regular
     path pushes it here, on the caller's thread. */
  if (!audio_thread_mode)
    audio_sample_batch(audio, AUDIO_FRAMES_PER_RUN);

  counter++;
  memcpy(save_ram, &counter, sizeof(counter));
  run_frames++;
}

void *retro_get_memory_data(unsigned id) {
  return id == RETRO_MEMORY_SAVE_RAM ? (void *)save_ram : NULL;
}

size_t retro_get_memory_size(unsigned id) {
  return id == RETRO_MEMORY_SAVE_RAM ? SAVE_SIZE : 0;
}


size_t retro_serialize_size(void) {
  return DUMMY_STATE_SIZE;
}

bool retro_serialize(void *data, size_t size) {
  if (!data || size < DUMMY_STATE_SIZE)
    return false;
  uint8_t *state = (uint8_t *)data;
  memcpy(state, save_ram, 8);
  memcpy(state + 8, &run_frames, 8);
  memcpy(state + 16, &pointer_x, 2);
  memcpy(state + 18, &pointer_y, 2);
  state[20] = pointer_pressed ? 1 : 0;
  memcpy(state + 21, &lightgun_x, 2);
  memcpy(state + 23, &lightgun_y, 2);
  memcpy(state + 25, &lightgun_flags, 4);
  uint32_t reported_flags = (disk_flags & ~1u) | (disk_ejected ? 1u : 0u);
  memcpy(state + 29, &reported_flags, 4);
  memcpy(state + 33, &disk_hash, 4);
  memcpy(state + 37, &disk_count, 4);
  state[41] = disk_ext_installed ? 1 : 0;
  memcpy(state + 42, &disk_index, 4);
  state[46] = disk_ejected ? 1 : 0;
  memset(state + 47, 0, DUMMY_STATE_SIZE - 47);
  return true;
}

bool retro_unserialize(const void *data, size_t size) {
  if (!data || size < DUMMY_STATE_SIZE)
    return false;
  const uint8_t *state = (const uint8_t *)data;
  memcpy(save_ram, state, 8);
  memcpy(&run_frames, state + 8, 8);
  memcpy(&pointer_x, state + 16, 2);
  memcpy(&pointer_y, state + 18, 2);
  pointer_pressed = state[20] != 0;
  memcpy(&lightgun_x, state + 21, 2);
  memcpy(&lightgun_y, state + 23, 2);
  memcpy(&lightgun_flags, state + 25, 4);
  memcpy(&disk_hash, state + 33, 4);
  memcpy(&disk_count, state + 37, 4);
  memcpy(&disk_index, state + 42, 4);
  disk_ejected = state[46] != 0;
  /* Byte 41 and the disk flags are what this core saw of the frontend, not
     emulation state: a restore must not rewrite them, or the suite could no
     longer tell which interface was offered and in which order. */
  return true;
}
unsigned retro_api_version(void) {
  return RETRO_API_VERSION;
}
