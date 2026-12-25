#include <rex/input/nx/nx_input_driver.h>

#include <cstdio>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdlib>
#include <cstring>

#include <rex/input/flags.h>
#include <rex/logging.h>
#include <rex/nx_menu.h>

extern "C" [[noreturn]] void rex_nx_quick_exit(const char* why, bool to_menu);  // switch/host/switch_nx.cpp
extern "C" volatile unsigned rex_nx_frame_draws, rex_nx_swaps;                  // switch/host/switch_nx.cpp: draws of the last swap
extern "C" void __gcov_dump(void) __attribute__((weak));  // libgcov, in a TMNT_PGO=gen build only

namespace rex::input::nx {

namespace {

constexpr DeviceId kPad = static_cast<DeviceId>(0x4E580000);  // "NX"

// By position, as on the 360 pad: the button at the bottom is the 360's A, the one on the right its B (the user's word,
// 2026-12-25). In menus A confirms and B cancels all the same: menu_buttons_nx.cpp swaps the two there.
struct ButtonMap {
  uint64_t nx;
  uint16_t x360;
};
constexpr ButtonMap kButtons[] = {
    {HidNpadButton_B, X_INPUT_GAMEPAD_A},
    {HidNpadButton_A, X_INPUT_GAMEPAD_B},
    {HidNpadButton_Y, X_INPUT_GAMEPAD_X},
    {HidNpadButton_X, X_INPUT_GAMEPAD_Y},
    {HidNpadButton_Plus, X_INPUT_GAMEPAD_START},
    {HidNpadButton_Minus, X_INPUT_GAMEPAD_BACK},
    {HidNpadButton_L, X_INPUT_GAMEPAD_LEFT_SHOULDER},
    {HidNpadButton_R, X_INPUT_GAMEPAD_RIGHT_SHOULDER},
    {HidNpadButton_StickL, X_INPUT_GAMEPAD_LEFT_THUMB},
    {HidNpadButton_StickR, X_INPUT_GAMEPAD_RIGHT_THUMB},
    {HidNpadButton_Up, X_INPUT_GAMEPAD_DPAD_UP},
    {HidNpadButton_Down, X_INPUT_GAMEPAD_DPAD_DOWN},
    {HidNpadButton_Left, X_INPUT_GAMEPAD_DPAD_LEFT},
    {HidNpadButton_Right, X_INPUT_GAMEPAD_DPAD_RIGHT},
};

// For the settings menu: the physical A confirms there.
constexpr uint16_t SwapAB(uint16_t b) {
  return uint16_t((b & ~(X_INPUT_GAMEPAD_A | X_INPUT_GAMEPAD_B)) | (b & X_INPUT_GAMEPAD_A ? X_INPUT_GAMEPAD_B : 0) |
                  (b & X_INPUT_GAMEPAD_B ? X_INPUT_GAMEPAD_A : 0));
}
static_assert(SwapAB(X_INPUT_GAMEPAD_A) == X_INPUT_GAMEPAD_B && SwapAB(X_INPUT_GAMEPAD_B) == X_INPUT_GAMEPAD_A &&
              SwapAB(X_INPUT_GAMEPAD_X | X_INPUT_GAMEPAD_START) == (X_INPUT_GAMEPAD_X | X_INPUT_GAMEPAD_START));

// The file sdmc:/switch/tmnt/bench, "<seconds in the level> [sdmc:/path of the NRO to start after it] [more]": the pad plays by
// itself to the first level, fights there for that long and leaves the game, so a build is measured without a person. It
// follows the picture (draws a frame), as the PC's lvl2.sh does: the title has 45-60, the menus fewer, a level 300 or more.
// "more" = so many further runs: the game starts itself again, and the NRO only after the last one (a test of the way out).
struct Bench {
  bool on = false;
  uint32_t level_s = 0;
  char next[128] = "";
  const char* why = "the bench is over";  // rex_nx_quick_exit asks for less room with these words
  uint64_t start_ms = 0, level_ms = 0, seen_ms = 0;
};
Bench g_bench;

uint64_t NowMs() { return armTicksToNs(armGetSystemTick()) / 1000000ull; }

void LoadBench() {
  FILE* fp = std::fopen("sdmc:/switch/tmnt/bench", "r");
  if (!fp) return;
  unsigned more = 0;
  if (std::fscanf(fp, "%u %127s %u", &g_bench.level_s, g_bench.next, &more) >= 1) g_bench.on = true;
  std::fclose(fp);
  unlink("sdmc:/switch/tmnt/bench");  // one run: the next start by a person plays as always
  if (more)
    if (FILE* again = std::fopen("sdmc:/switch/tmnt/bench", "w")) {
      std::fprintf(again, "%u %s %u\n", g_bench.level_s, g_bench.next, more - 1);
      if (std::fclose(again) == 0) {
        std::strcpy(g_bench.next, "sdmc:/switch/tmnt/tmnt.nro");
        g_bench.why = "the bench starts its next run";
      }
    }
  g_bench.start_ms = NowMs();
  std::printf("[nx] bench: %s, %u s in the level, then %s\n", g_bench.on ? "on" : "no number in the file", g_bench.level_s,
              g_bench.next[0] ? g_bench.next : "the loader");
  std::fflush(stdout);
}

// The 360's buttons for this moment.
uint16_t BenchPad(int16_t* lx, int16_t* ly) {
  const uint64_t now = NowMs();
  const unsigned draws = rex_nx_frame_draws;
  if (draws < 300) g_bench.seen_ms = 0;
  else if (!g_bench.seen_ms) g_bench.seen_ms = now;
  const bool level = g_bench.seen_ms && now - g_bench.seen_ms > 3000;
  if (level && !g_bench.level_ms) {
    g_bench.level_ms = now;
    std::printf("[nx] bench: level after %llu s, swap #%u\n", (unsigned long long)((now - g_bench.start_ms) / 1000), rex_nx_swaps);
    std::fflush(stdout);
  }
  const uint64_t limit = g_bench.level_ms ? g_bench.level_ms + g_bench.level_s * 1000ull : g_bench.start_ms + 240000;
  if (now > limit) {
    g_bench.on = false;
    std::printf("[nx] bench: %s, swap #%u\n", g_bench.level_ms ? "done" : "NO LEVEL in 240 s", rex_nx_swaps);
    if (g_bench.next[0]) std::printf("[nx] bench: next %s: 0x%X\n", g_bench.next, envSetNextLoad(g_bench.next, g_bench.next));
    if (__gcov_dump && g_bench.level_ms) {  // TMNT_PGO=gen (switch/switch.cmake): the branch counts of this run, not of a stay in the menus
      mkdir("sdmc:/switch/tmnt/gcda", 0777);
      __gcov_dump();
      std::printf("[nx] bench: the profile is written, %llu ms\n", (unsigned long long)(NowMs() - now));
    }
    rex_nx_quick_exit(g_bench.why, true);
  }
  if (!level) {
    // As lvl2.sh, every 2.5 s: START on the title (else B), then B, then a step to the right. In menus the 360's B confirms
    // (menu_buttons_nx.cpp). The B after START is needed: the menu behind the title has as many draws as the title and does
    // not take START. Without it a run stood there for 50 s, 200 s or to its end.
    const uint64_t t = now % 2500;
    if (t >= 1000 && t < 1800) *lx = 32767;
    if (t < 300 && draws >= 45 && draws <= 60) return X_INPUT_GAMEPAD_START;
    return t < 300 || (t >= 500 && t < 800) ? X_INPUT_GAMEPAD_B : 0;
  }
  // 1.5 s to the right (and up or down, in turn), then blows, a jump and a blow.
  const uint64_t t = (now - g_bench.level_ms) % 4000, round = (now - g_bench.level_ms) / 4000;
  if (t < 1500) {
    *lx = 32767;
    if (t < 400) *ly = round % 2 ? 20000 : -20000;
    return 0;
  }
  if (t >= 2900 && t < 3100) return X_INPUT_GAMEPAD_A;
  return (t / 150) % 2 ? X_INPUT_GAMEPAD_X : 0;
}

int16_t ClampStick(int32_t v) {
  if (v > 32767) v = 32767;
  if (v < -32767) v = -32767;
  return static_cast<int16_t>(v);
}

}  // namespace

NXInputDriver::NXInputDriver(rex::ui::Window* window, size_t window_z_order)
    : InputDriver(window, window_z_order) {}

NXInputDriver::~NXInputDriver() = default;

X_STATUS NXInputDriver::Setup() {
  padConfigureInput(1, HidNpadStyleSet_NpadStandard);
  padInitializeDefault(&pad_);
  rumble_enabled_ = access("sdmc:/switch/tmnt/norumble", F_OK) != 0;
  vib_ok_[0] = R_SUCCEEDED(hidInitializeVibrationDevices(vib_[0], 2, HidNpadIdType_Handheld, HidNpadStyleTag_NpadHandheld));
  // ponytail: the No1 handles are made for the style present at start (Pro Controller or a Joy-Con pair);
  // a controller swapped later keeps the handheld set or none until the next start.
  const u32 style1 = hidGetNpadStyleSet(HidNpadIdType_No1);
  vib_ok_[1] = R_SUCCEEDED(hidInitializeVibrationDevices(vib_[1], 2, HidNpadIdType_No1,
                                                          (style1 & HidNpadStyleTag_NpadFullKey) ? HidNpadStyleTag_NpadFullKey : HidNpadStyleTag_NpadJoyDual));
  REXLOG_INFO("[nx] input: libnx pad (handheld / Joy-Con pair / Pro Controller) as gamepad 0; rumble {} (handheld {}, No1 {})",
              rumble_enabled_ ? "on" : "off (norumble)", vib_ok_[0] ? "ok" : "no", vib_ok_[1] ? "ok" : "no");
  return X_STATUS_SUCCESS;
}

void NXInputDriver::EnumerateDevices(std::vector<DeviceInfo>& out) {
  DeviceInfo info;
  info.id = kPad;
  info.name = "Switch pad";
  info.synthetic = false;
  out.push_back(info);
}

X_RESULT NXInputDriver::GetDeviceCapabilities(DeviceId id, uint32_t flags, X_INPUT_CAPABILITIES* out_caps) {
  (void)flags;
  if (id != kPad) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  if (out_caps) {
    std::memset(out_caps, 0, sizeof(*out_caps));
    out_caps->type = 0x01;      // XINPUT_DEVTYPE_GAMEPAD
    out_caps->sub_type = 0x01;  // XINPUT_DEVSUBTYPE_GAMEPAD
    out_caps->gamepad.buttons = 0xFFFF;
    out_caps->gamepad.left_trigger = 0xFF;
    out_caps->gamepad.right_trigger = 0xFF;
    out_caps->gamepad.thumb_lx = static_cast<int16_t>(0x7FFF);
    out_caps->gamepad.thumb_ly = static_cast<int16_t>(0x7FFF);
    out_caps->gamepad.thumb_rx = static_cast<int16_t>(0x7FFF);
    out_caps->gamepad.thumb_ry = static_cast<int16_t>(0x7FFF);
    out_caps->vibration.left_motor_speed = 0xFFFF;
    out_caps->vibration.right_motor_speed = 0xFFFF;
  }
  return X_ERROR_SUCCESS;
}

// Scheduled presses from sdmc:/switch/tmnt/pad.txt, one per line: "<seconds>:<BUTTON>[+BUTTON][:<hold ms>]"
// (START BACK A B X Y LB RB LT RT UP DOWN LEFT RIGHT LS RS, the sticks LSUP LSDOWN LSLEFT LSRIGHT RSUP
// RSDOWN RSLEFT RSRIGHT; the names are the 360's, so in the game's menus B confirms and A cancels; the hold defaults to 200 ms), seconds
// from the driver's start. Test automation in Eden and on the console: the keyboard in Eden needs
// focus, this does not. A "#" starts a comment.
void NXInputDriver::LoadSchedule() {
  schedule_loaded_ = true;
  LoadBench();
  t0_tick_ = armGetSystemTick();
  FILE* fp = std::fopen("sdmc:/switch/tmnt/pad.txt", "r");
  if (!fp) return;
  struct Name {
    const char* name;
    uint16_t bit;
  };
  static const Name names[] = {{"START", X_INPUT_GAMEPAD_START}, {"BACK", X_INPUT_GAMEPAD_BACK},
                               {"A", X_INPUT_GAMEPAD_A},         {"B", X_INPUT_GAMEPAD_B},
                               {"X", X_INPUT_GAMEPAD_X},         {"Y", X_INPUT_GAMEPAD_Y},
                               {"LB", X_INPUT_GAMEPAD_LEFT_SHOULDER}, {"RB", X_INPUT_GAMEPAD_RIGHT_SHOULDER},
                               {"UP", X_INPUT_GAMEPAD_DPAD_UP},  {"DOWN", X_INPUT_GAMEPAD_DPAD_DOWN},
                               {"LEFT", X_INPUT_GAMEPAD_DPAD_LEFT}, {"RIGHT", X_INPUT_GAMEPAD_DPAD_RIGHT},
                               {"LS", X_INPUT_GAMEPAD_LEFT_THUMB}, {"RS", X_INPUT_GAMEPAD_RIGHT_THUMB}};
  char line[128];
  while (std::fgets(line, sizeof(line), fp)) {
    if (line[0] == '#' || line[0] == '\n') continue;
    char* p = line;
    double seconds = std::strtod(p, &p);
    if (*p != ':') continue;
    p++;
    Scheduled s{};
    s.start_tick = t0_tick_ + armNsToTicks(uint64_t(seconds * 1e9));
    uint32_t hold_ms = 200;
    char* buttons = p;
    char* colon = std::strchr(p, ':');
    if (colon) {
      *colon = 0;
      hold_ms = uint32_t(std::strtoul(colon + 1, nullptr, 10));
    }
    for (char* tok = std::strtok(buttons, "+ \r\n"); tok; tok = std::strtok(nullptr, "+ \r\n")) {
      for (const Name& n : names) {
        if (std::strcmp(tok, n.name) == 0) s.buttons |= n.bit;
      }
      if (std::strcmp(tok, "LT") == 0) s.left_trigger = true;
      if (std::strcmp(tok, "RT") == 0) s.right_trigger = true;
      if (std::strcmp(tok, "LSUP") == 0) s.ly = 32767;
      if (std::strcmp(tok, "LSDOWN") == 0) s.ly = -32767;
      if (std::strcmp(tok, "LSLEFT") == 0) s.lx = -32767;
      if (std::strcmp(tok, "LSRIGHT") == 0) s.lx = 32767;
      if (std::strcmp(tok, "RSUP") == 0) s.ry = 32767;
      if (std::strcmp(tok, "RSDOWN") == 0) s.ry = -32767;
      if (std::strcmp(tok, "RSLEFT") == 0) s.rx = -32767;
      if (std::strcmp(tok, "RSRIGHT") == 0) s.rx = 32767;
    }
    s.end_tick = s.start_tick + armNsToTicks(uint64_t(hold_ms) * 1000000ull);
    schedule_.push_back(s);
  }
  std::fclose(fp);
  std::printf("[nx] pad: %zu scheduled presses from pad.txt\n", schedule_.size());
  std::fflush(stdout);
}

X_RESULT NXInputDriver::GetDeviceState(DeviceId id, X_INPUT_STATE* out_state) {
  if (id != kPad) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  if (!schedule_loaded_) LoadSchedule();
  padUpdate(&pad_);
  // How often the game polls the pad (every poll reads libnx's current HID state: no queue, no extra
  // latency on this side): "[nx] pad: N polls/s" once a second.
  {
    static uint64_t window_start = 0;
    static uint32_t polls = 0;
    const uint64_t now = armGetSystemTick();
    polls++;
    if (!window_start) window_start = now;
    if (now - window_start >= armNsToTicks(1000000000ull)) {
      std::printf("[nx] pad: %u polls/s\n", polls);
      window_start = now;
      polls = 0;
    }
  }
  uint64_t held = padGetButtons(&pad_);
  uint16_t scheduled = 0;
  bool scheduled_lt = false, scheduled_rt = false;
  int16_t slx = 0, sly = 0, srx = 0, sry = 0;
  if (!schedule_.empty()) {
    const uint64_t now = armGetSystemTick();
    for (Scheduled& s : schedule_) {
      if (now >= s.start_tick && now < s.end_tick) {
        scheduled |= s.buttons;
        scheduled_lt |= s.left_trigger;
        scheduled_rt |= s.right_trigger;
        if (s.lx) slx = s.lx;
        if (s.ly) sly = s.ly;
        if (s.rx) srx = s.rx;
        if (s.ry) sry = s.ry;
        if (!s.logged) {
          s.logged = true;
          std::printf("[nx] pad: scheduled press buttons 0x%04X at %llu s\n", s.buttons,
                      (unsigned long long)(armTicksToNs(now - t0_tick_) / 1000000000ull));
          std::fflush(stdout);
        }
      }
    }
    if (scheduled || scheduled_lt || scheduled_rt || slx || sly || srx || sry) held ^= 0x8000000000000000ull;  // a change: a new packet
  }
  if (g_bench.on) {
    const uint16_t pad = BenchPad(&slx, &sly);
    scheduled |= pad;
    held ^= uint64_t(pad) << 40 ^ uint64_t(slx != 0) << 60 ^ uint64_t(sly > 0) << 61 ^ uint64_t(sly < 0) << 62;  // every change: a new packet
  }
  const HidAnalogStickState left = padGetStickPos(&pad_, 0);
  const HidAnalogStickState right = padGetStickPos(&pad_, 1);
  if (out_state) {
    std::memset(out_state, 0, sizeof(*out_state));
    uint16_t buttons = 0;
    for (const ButtonMap& m : kButtons) {
      if (held & m.nx) buttons |= m.x360;
    }
    out_state->gamepad.buttons = buttons | scheduled;
    out_state->gamepad.left_trigger = (held & HidNpadButton_ZL) || scheduled_lt ? 0xFF : 0;
    out_state->gamepad.right_trigger = (held & HidNpadButton_ZR) || scheduled_rt ? 0xFF : 0;
    out_state->gamepad.thumb_lx = slx ? slx : ClampStick(left.x);
    out_state->gamepad.thumb_ly = sly ? sly : ClampStick(left.y);
    out_state->gamepad.thumb_rx = srx ? srx : ClampStick(right.x);
    out_state->gamepad.thumb_ry = sry ? sry : ClampStick(right.y);
    if (held != last_buttons_) {
      packet_number_++;
      last_buttons_ = held;
    }
    out_state->packet_number = packet_number_;
    // The settings menu (nx_menu.cpp): minus opens it; while it is open the game sees an idle pad.
    if (rex_nx_menu_input(SwapAB(buttons) | scheduled, out_state->gamepad.thumb_lx, out_state->gamepad.thumb_ly)) {
      std::memset(&out_state->gamepad, 0, sizeof(out_state->gamepad));
    }
  }
  return X_ERROR_SUCCESS;
}

X_RESULT NXInputDriver::SetDeviceVibration(DeviceId id, X_INPUT_VIBRATION* vibration) {
  if (id != kPad) return X_ERROR_DEVICE_NOT_CONNECTED;
  if (!vibration || !rumble_enabled_ || !rex_nx_setting_rumble()) return X_ERROR_SUCCESS;
  const uint16_t left = vibration->left_motor_speed, right = vibration->right_motor_speed;
  // The 360's left motor is the heavy low-frequency one, the right the light high-frequency one; the
  // Switch's actuators take an amplitude per frequency band. Both Joy-Cons get the same values.
  HidVibrationValue v{};
  v.amp_low = left / 65535.0f;
  v.freq_low = 160.0f;
  v.amp_high = right / 65535.0f;
  v.freq_high = 320.0f;
  HidVibrationValue values[2] = {v, v};
  const int set = padIsHandheld(&pad_) ? 0 : 1;
  if (vib_ok_[set]) hidSendVibrationValues(vib_[set], values, 2);
  if (++rumble_calls_ <= 5 || rumble_calls_ % 500 == 0) {
    std::printf("[nx] rumble #%u: left %u right %u (%s)\n", rumble_calls_, left, right, set ? "No1" : "handheld");
    std::fflush(stdout);
  }
  return X_ERROR_SUCCESS;
}

X_RESULT NXInputDriver::GetDeviceKeystroke(DeviceId id, uint32_t flags, X_INPUT_KEYSTROKE* out_keystroke) {
  (void)flags;
  (void)out_keystroke;
  return id == kPad ? X_ERROR_EMPTY : X_ERROR_DEVICE_NOT_CONNECTED;
}

}  // namespace rex::input::nx
