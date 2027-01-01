// Super Mario All-Stars port: the Android side (SDL window and event loop, frame
// pacing, touch, app lifecycle, the ROM picker), as the Mickey & Donald
// Collection's. The application itself is app/app.cpp.
#include <SDL.h>
#include <SDL_syswm.h>
#include <android/native_window.h>
#include <dlfcn.h>
#include <jni.h>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include "app/app.h"
#include "app/edition.h"
#include "app/msupack.h"
#include "app/refreshclock.h"
#include "app/sys.h"
#include "app/vkeys.h"
#include "platform/android/lowlag.h"

namespace {
// Calls a static method of SmasActivity (the SDL activity) through JNI.
jint callActivityInt(const char* name) {
  JNIEnv* env = (JNIEnv*)SDL_AndroidGetJNIEnv();
  jobject act = (jobject)SDL_AndroidGetActivity();
  if (!env || !act) return -2;
  jclass cls = env->GetObjectClass(act);
  jint r = -2;
  if (jmethodID m = env->GetStaticMethodID(cls, name, "()I")) r = env->CallStaticIntMethod(cls, m);
  env->ExceptionClear();
  env->DeleteLocalRef(cls);
  env->DeleteLocalRef(act);
  return r;
}

void callActivityVoid(const char* name) {
  JNIEnv* env = (JNIEnv*)SDL_AndroidGetJNIEnv();
  jobject act = (jobject)SDL_AndroidGetActivity();
  if (!env || !act) return;
  jclass cls = env->GetObjectClass(act);
  if (jmethodID m = env->GetStaticMethodID(cls, name, "()V")) env->CallStaticVoidMethod(cls, m);
  env->ExceptionClear();
  env->DeleteLocalRef(cls);
  env->DeleteLocalRef(act);
}

LowLag g_lag;  // (kept over App: the display's surface is SDL's)

std::string callActivityString(const char* name) {
  JNIEnv* env = (JNIEnv*)SDL_AndroidGetJNIEnv();
  jobject act = (jobject)SDL_AndroidGetActivity();
  std::string out;
  if (!env || !act) return out;
  jclass cls = env->GetObjectClass(act);
  if (jmethodID m = env->GetStaticMethodID(cls, name, "()Ljava/lang/String;"))
    if (jstring r = (jstring)env->CallStaticObjectMethod(cls, m)) {
      if (const char* c = env->GetStringUTFChars(r, nullptr)) {
        out = c;
        env->ReleaseStringUTFChars(r, c);
      }
      env->DeleteLocalRef(r);
    }
  env->ExceptionClear();
  env->DeleteLocalRef(cls);
  env->DeleteLocalRef(act);
  return out;
}

// Tells Android the game runs at 60 fps (ANativeWindow_setFrameRate, Android
// 11+), so a phone with an adaptive display can run it at 60 Hz or a multiple.
void setFrameRate(SDL_Window* w) {
  typedef int32_t (*SetFrameRate)(ANativeWindow*, float, int8_t);
  static SetFrameRate fn = (SetFrameRate)dlsym(RTLD_DEFAULT, "ANativeWindow_setFrameRate");
  SDL_SysWMinfo info;
  SDL_VERSION(&info.version);
  if (fn && w && SDL_GetWindowWMInfo(w, &info) && info.subsystem == SDL_SYSWM_ANDROID && info.info.android.window)
    fn(info.info.android.window, (float)Snes::kFrameRate, 1 /* ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_FIXED_SOURCE */);
}

std::vector<std::wstring> romDirs(const std::wstring& data) {
  std::vector<std::wstring> dirs = {pathJoin(data, L"roms")};
  if (const char* ext = SDL_AndroidGetExternalStoragePath()) {
    dirs.push_back(widenUtf8(ext));
    dirs.push_back(pathJoin(widenUtf8(ext), L"roms"));
  }
  return dirs;
}
}  // namespace

void openUrl(const char* url) { SDL_OpenURL(url); }

bool httpGet(const char* url, std::string& out) {
  out.clear();
  JNIEnv* env = (JNIEnv*)SDL_AndroidGetJNIEnv();  // (attaches this thread)
  jobject act = (jobject)SDL_AndroidGetActivity();
  if (!env || !act) return false;
  jclass cls = env->GetObjectClass(act);
  if (jmethodID m = env->GetStaticMethodID(cls, "httpGet", "(Ljava/lang/String;)Ljava/lang/String;")) {
    jstring u = env->NewStringUTF(url);
    jstring r = (jstring)env->CallStaticObjectMethod(cls, m, u);
    if (r) {
      if (const char* c = env->GetStringUTFChars(r, nullptr)) {
        out = c;
        env->ReleaseStringUTFChars(r, c);
      }
      env->DeleteLocalRef(r);
    }
    env->DeleteLocalRef(u);
  }
  env->ExceptionClear();
  env->DeleteLocalRef(cls);
  env->DeleteLocalRef(act);
  return !out.empty();
}
void openFolder(const std::wstring&) {}

// (Android has one full-screen window: the aspect and scaling settings apply as it's drawn)
void App::applyDisplayMode() {}

// The ROM: in the app's own "roms" folder (where the picker copies it), or its
// external files folder (Android/data/<app>/files, and a "roms" folder there).
bool App::findRom(std::wstring* out, RomCheck accept) {
  for (const std::wstring& dir : romDirs(exeDir)) {
    std::vector<std::wstring> names;
    if (!listFiles(dir, names)) continue;
    for (const std::wstring& n : names) {
      std::wstring lower = n;
      for (wchar_t& c : lower) c = (wchar_t)towlower(c);
      bool sfc = false;
      for (const wchar_t* ext : {L".sfc", L".smc", L".swc", L".fig"})
        sfc = sfc || (lower.size() > 4 && lower.compare(lower.size() - 4, 4, ext) == 0);
      if (!sfc) continue;
      std::wstring p = pathJoin(dir, n);
      std::vector<uint8_t> data;
      if (readAll(p, data) && accept(data, nullptr)) {
        *out = p;
        return true;
      }
    }
  }
  return false;
}

void App::pickRom() {
  if (pickingRom) return;
  pickingRom = true;
  std::wstring p;
  hadSmwRom = !smwRomData.empty() || findRom(&p, isSmwRomFile);
  callActivityVoid("pickRoms");
}

// (Options > Display > Reduce Input Lag: what it comes to now)
std::string App::inputLagNote() {
  const double ms = g_lag.lagMs();
  return ms > 0 ? std::to_string((int)std::lround(ms)) + " ms" + (g_lag.resting() ? " (no time to spare)" : "") : std::string();
}

// The picker runs over the app (paused meanwhile); when it closes, the copied
// files are looked through at once.
void App::pollPick() {
  if (!pickingRom) return;
  jint r = callActivityInt("pollPickResult");
  if (r == -1) return;
  pickingRom = false;
  const bool forSmw = pickForSmw;
  pickForSmw = false;
  if (r <= 0) {
    if (forSmw && smwRomData.empty()) setSmwEnabled(false);
    return;
  }
  romPoll = smwPoll = 0;
  const bool wantAllStars = !kSmwOnly && !snes, wantSmw = kSmwOnly || cfg.smwEnabled > 0;
  pollRom(0);
  // (Super Mario World's ROM picked while it was off for want of it: on, as on the other systems)
  std::wstring p;
  if (!hadSmwRom && smwRomData.empty() && findRom(&p, isSmwRomFile)) setSmwEnabled(true);
  const bool gotSmw = !hadSmwRom && !smwRomData.empty();
  if (forSmw && smwRomData.empty()) setSmwEnabled(false);
  if (wantAllStars ? !snes && !gotSmw : wantSmw && smwRomData.empty())
    menu.notify(std::string("That isn't the ") + (wantAllStars ? "Super Mario All-Stars" : "Super Mario World") +
                    " (USA) ROM" + (wantAllStars || kSmwOnly ? " - see the game card" : ""),
                4.0f);
}

// A cover or the background chosen with the system picker (copied into
// files/covers by SmasActivity.pickImage), read again once it's there.
void App::pickArt(int card) {
  if (pickingArt) return;
  JNIEnv* env = (JNIEnv*)SDL_AndroidGetJNIEnv();
  jobject act = (jobject)SDL_AndroidGetActivity();
  if (!env || !act) return;
  jclass cls = env->GetObjectClass(act);
  if (jmethodID m = env->GetStaticMethodID(cls, "pickImage", "(Ljava/lang/String;)V")) {
    jstring name = env->NewStringUTF(Launcher::artName(card));
    env->CallStaticVoidMethod(cls, m, name);
    env->DeleteLocalRef(name);
    pickingArt = true;
  }
  env->ExceptionClear();
  env->DeleteLocalRef(cls);
  env->DeleteLocalRef(act);
}

void App::pollArtPick() {
  if (!pickingArt) return;
  jint r = callActivityInt("pollImageResult");
  if (r == -1) return;
  pickingArt = false;
  if (r <= 0) return;
  applyLauncherArt(true);
  menu.notify("Picture added", 2.5f);
}

// MSU-1 music packs chosen with the system picker (MsuImport.java copies them
// into the msu folder on a thread of its own; pollMsuAdd waits for it): a pack
// from a .zip or loose files, or from a folder; or, `pack` given, the patch for
// one that has none.
void App::addMsu(bool folder, const std::wstring& pack) {
  if (!msuAdding.empty()) return;  // (one at a time)
  JNIEnv* env = (JNIEnv*)SDL_AndroidGetJNIEnv();
  jobject act = (jobject)SDL_AndroidGetActivity();
  if (!env || !act) return;
  makeDir(msuDir);
  jclass cls = env->GetObjectClass(act);
  if (jmethodID m = env->GetStaticMethodID(cls, "pickMsu", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V")) {
    jstring d = env->NewStringUTF(narrow(msuDir).c_str()), k = env->NewStringUTF(folder ? "folder" : "files"),
            p = env->NewStringUTF(narrow(pack).c_str());
    env->CallStaticVoidMethod(cls, m, d, k, p);
    env->DeleteLocalRef(d);
    env->DeleteLocalRef(k);
    env->DeleteLocalRef(p);
    msuPicking = true;
    msuPatchPick = !pack.empty();
  }
  env->ExceptionClear();
  env->DeleteLocalRef(cls);
  env->DeleteLocalRef(act);
}

void App::stopMsuAdd() { callActivityVoid("stopMsu"); }

// Something to tell about it: a page of its own over the menu (it's more than
// a line), or with the menu closed a notification.
void App::msuTell(const std::string& title, const std::string& text) {
  logf("music pack: %s %s", title.c_str(), text.c_str());
  if (!menu.open()) {
    menu.notify(title + ". " + text, 8.0f);
    return;
  }
  auto p = std::make_shared<MenuPage>();
  p->title = title;
  p->items.push_back(MenuItem::action("OK", [this]() { menu.pop(); }, text));
  menu.push(p);
}

// ... or to ask: the patch a pack needs.
void App::msuAskPatch(const std::wstring& pack, const std::string& title, const std::string& text) {
  logf("music pack %s: %s", narrow(pack).c_str(), text.c_str());
  if (!menu.open()) {
    menu.notify(title + ". See Options > Audio", 8.0f);
    return;
  }
  auto p = std::make_shared<MenuPage>();
  p->title = title;
  p->items.push_back(MenuItem::action("Choose the Patch", [this, pack]() {
    const std::wstring to = pack;  // (popping destroys this item)
    menu.pop();
    addMsu(false, to);
  }, text));
  p->items.push_back(MenuItem::action("Later", [this]() { menu.pop(); },
                                      "The pack is kept. Options > Audio has Choose Its Patch while it's selected."));
  menu.push(p);
}

void App::pollMsuAdd() {
  if (!msuPicking || ++msuTick % 6) return;
  const std::string r = callActivityString("pollMsu");
  if (r.empty()) return;  // (the picker is open)
  if (r[0] == '%') {
    const bool first = msuAdding.empty();
    msuAdding = "Adding " + (r.size() > 1 ? r.substr(1) + "%" : std::string("..."));
    if (first) menu.refresh();  // (the Audio page: Stop in place of the pickers)
    return;
  }
  msuPicking = false;
  msuAdding.clear();
  if (r[0] == 'e') msuTell(msuPatchPick ? "Patch not added" : "Music pack not added", r.substr(1));
  else if (r[0] == 'p') msuAdded(widenUtf8(r.substr(1).c_str()));
  menu.refresh();
}

// Has the pack all it needs, and is its patch for the ROM? (None yet: found out
// when its game starts.)
bool App::msuPackFits(const std::wstring& name, bool smw, MsuPack& pk, std::string& err) {
  if (!findMsuPack(msuDir, name, pk, &err)) return false;
  std::vector<uint8_t> rom = smw ? smwRomData : romData, patch;
  if (rom.empty()) return true;
  if ((rom.size() & 0x3ff) == 0x200) rom.erase(rom.begin(), rom.begin() + 0x200);
  if (!readFile(pk.patch, patch, 16u << 20)) {
    err = "its patch can't be read";
    return false;
  }
  return applyRomPatch(patch, rom, &err);
}

// A pack (or its patch) is in the msu folder: checked, and chosen for its game.
void App::msuAdded(const std::wstring& name) {
  MsuPack pk;
  std::string err;
  findMsuPack(msuDir, name, pk, nullptr);
  // (the tracks' names come first: a patch for the other game is a wrong pick)
  const int named = msuTracksGame(pk), g = named ? named : msuPackGame(msuDir, name);
  const bool smw = kSmwOnly || g == 2 || (g == 0 && smwActive);
  bool ok = msuPackFits(name, smw, pk, err);
  std::vector<uint8_t> patch;
  if (ok && readFile(pk.patch, patch, 16u << 20) && msuPatchGame(patch) == (smw ? 1 : 2)) {
    ok = false;  // (an IPS patch goes on any ROM: told by how far it reaches)
    err = std::string("it's for ") + (smw ? "Super Mario All-Stars" : "Super Mario World");
  }
  const char* const what = smw ? "Super Mario World" : "Super Mario All-Stars";
  if (kSmwOnly && g == 1) {
    msuTell("That pack is for All-Stars", "Its music is for Super Mario All-Stars, so it can't play here. Remove a "
            "Music Pack, on the same page, deletes it again.");
    return;
  }
  // (chosen even if it has no patch yet: the page then says so, and has the picker for it)
  (smw ? cfg.smwMsuPack : cfg.msuPack) = name;
  if (smw) syncSmwMusic();
  if (inLauncher && !smw) {
    msuLoaded = L"?";  // (read again even if it was the one in use: its patch is new)
    reloadForMsu();
  }
  cfg.save(configPath);
  if (!ok && pk.patch.empty()) {
    msuAskPatch(name, "Now its MSU-1 patch",
                std::string("The tracks are in. An MSU-1 patch (.bps or .ips) makes the game play them, and this "
                            "download has none: it's usually a separate one, for ") + what +
                    ". Choose it as it is or in its .zip.");
    return;
  }
  if (!ok) {
    msuAskPatch(name, "That patch doesn't fit",
                "It can't be used: " + err + ". Choose the MSU-1 patch made for " + what + " (USA).");
    return;
  }
  const bool playing = !inLauncher && smw == smwActive;
  logf("music pack added: %s, %s, %d tracks, patch %s", narrow(name).c_str(), what, pk.tracks, narrow(pk.patch).c_str());
  msuTell("Music pack added",
          narrow(name) + ": " + std::to_string(pk.tracks) + " tracks for " + what + ". " +
              (playing ? "Choose Restart With This Pack to hear it now."
               : smw && smwRomData.empty() ? "It plays once Super Mario World is on, which needs its own ROM."
                                           : "It plays from the next time you start a game."));
}

// The packs, to delete one (they're big). From the launcher only: a game may
// be playing from it.
std::shared_ptr<MenuPage> App::pageRemoveMsu() {
  auto p = std::make_shared<MenuPage>();
  p->title = "Remove a Music Pack";
  p->rebuild = [this](MenuPage& pg) {
    namespace fs = std::filesystem;
    pg.items.clear();
    for (const std::wstring& n : listMsuPacks(msuDir)) {
      std::vector<std::wstring> files;
      uint64_t size = 0;
      const std::wstring dir = pathJoin(msuDir, n);
      listFiles(dir, files);
      std::error_code ec;
      for (const auto& f : files) {
        const auto s = fs::file_size(narrow(pathJoin(dir, f)), ec);
        if (!ec) size += s;
      }
      const std::string mb = std::to_string((size + (1u << 20) - 1) >> 20) + " MB";
      MenuItem it = MenuItem::action(narrow(n), [this, n, mb]() {
        menu.confirm("Delete this music pack?", [this, n]() {
          if (n.empty() || n.find(L'/') != std::wstring::npos || n[0] == L'.') return;
          if (cfg.msuPack == n) {
            cfg.msuPack.clear();
            reloadForMsu();  // (its files are closed first)
          }
          if (cfg.smwMsuPack == n) {
            cfg.smwMsuPack.clear();
            syncSmwMusic();
          }
          cfg.save(configPath);
          std::error_code e;
          fs::remove_all(narrow(pathJoin(msuDir, n)), e);
          logf("music pack removed: %s%s", narrow(n).c_str(), e ? " (not all of it)" : "");
          menu.notify(e ? "It couldn't be deleted" : "Music pack removed", 3.0f);
          menu.refresh();
        }, narrow(n) + " (" + mb + ")");
      }, "Deletes the app's copy, to free up space. The file or folder you added it from isn't touched.");
      it.valueText = [mb]() { return mb; };
      pg.items.push_back(it);
    }
    if (pg.items.empty()) pg.items.push_back(MenuItem::info("No music packs", "Options > Audio adds one."));
  };
  return p;
}

// Taps and drags: on the launcher's cards and buttons, the menus' rows; the
// on-screen pad's Menu button.
void App::touchFrame() {
  touch.layout((float)video.width(), (float)video.height());
  touch.inGame = !inLauncher && snes && !menu.open() && !(game && game->levelLoading());
  touch.visible = touchActive ? cfg.touchMode != 2 : cfg.touchMode == 1;
  touch.showFF = cfg.fastForward && !achLocked();
  touch.showRewind = cfg.rewind && !achLocked();
  if (touch.takePressed(TouchControls::BtnMenu) && touch.inGame) openMenu();
  float dy = touch.takeDrag(), x, y;
  bool tapped = touch.takeTap(&x, &y);
  if (menu.open()) {
    if (dy != 0) menu.drag(dy);
    if (tapped) menu.tap(x, y);
  } else if (inLauncher && tapped) {
    launcherTap = launcher.tap(x, y);
  }
}

bool App::init() {
  SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
  SDL_SetHint(SDL_HINT_ACCELEROMETER_AS_JOYSTICK, "0");
  SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");  // Back is a key (the menu, back), not "close the app"
  SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
  SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");
  if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0) return false;
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
  SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
  SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
  window = SDL_CreateWindow(kAppName, 0, 0, 0, 0,
                            SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_OPENGL | SDL_WINDOW_ALLOW_HIGHDPI);
  if (!window) return false;
  setFrameRate(window);

  const char* internal = SDL_AndroidGetInternalStoragePath();
  exeDir = widenUtf8(internal ? internal : ".");
  g_log = openFile(pathJoin(exeDir, kLogFile), "w");
  logf("starting, data dir %s", narrow(exeDir).c_str());
  configPath = pathJoin(exeDir, kIniFile);
  saveDir = pathJoin(exeDir, L"saves");
  const char* external = SDL_AndroidGetExternalStoragePath();
  shotDir = pathJoin(external ? widenUtf8(external) : exeDir, L"screenshots");
  msuDir = pathJoin(external ? widenUtf8(external) : exeDir, L"msu");  // (MSU-1 packs: Options > Audio, or over USB)
  patchDir = pathJoin(external ? widenUtf8(external) : exeDir, L"patches");  // (ROM patches: likewise)
  makeDir(saveDir);
  makeDir(pathJoin(exeDir, L"roms"));
  callActivityVoid("tidyMsu");  // (a pack the app was closed in the middle of adding)
  if (!cfg.load(configPath)) cfg.save(configPath);
  if (kSmwOnly) cfg.smwEnabled = 1;
  cfg.vsync = true;

  if (!video.init(window)) {
    logf("video init failed");
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, kAppName, "OpenGL ES 3.0 could not be started.",
                             window);
    return false;
  }
  logf("video ok %dx%d", video.width(), video.height());
  if (!audio.init(cfg.audioLatency)) menu.notify("Audio device unavailable");
  input.init();
  menu.setCanvas(video.canvas());
  menu.touchUi = true;
  menu.keysHint = L"Tap to choose      Drag to scroll      Back or \x2190 to go back";
  launcher.setHint(kSmwOnly ? "Tap the card to play" : "Tap a game to choose it, again to play");

  const bool haveRom = !kSmwOnly && loadRom();  // (on its own: Super Mario World's alone)
  if (kSmwOnly) loadSmwRom();
  const std::wstring& found = kSmwOnly ? smwRomPath : romPath;
  logf(!found.empty() ? "rom loaded: %s" : "rom not found%s", narrow(found).c_str());
  achStore.load(pathJoin(exeDir, L"achievements.ini"));
  launcher.setVersion(kAppVersion);
  launcher.setAllStarsOnly(cfg.launcherAllStars);
  playing = kSmwOnly ? GameId::SMW : Launcher::cardGame(cfg.lastGame);
  launcher.selectGame(playing);
  if (haveRom) romReady();
  applyConfig();
  inLauncher = true;
  if (!achStore.noticeShown) {
    achStore.noticeShown = true;
    achStore.save();
    if (cfg.achievements) achWelcome();
  }
  return true;
}

void App::shutdown() {
  saveSram();
  cfg.save(configPath);
  music.shutdown();
  launcher.releaseGpu();
  menu.setCanvas(nullptr);
  audio.shutdown();
  input.shutdown();
  video.shutdown();
  if (window) SDL_DestroyWindow(window);
  window = nullptr;
  if (g_log) fclose(g_log);
  g_log = nullptr;
  SDL_Quit();
}

// One pass per display refresh (SDL_GL_SwapWindow waits for it); the game
// frames due in each: RefreshClock.
void App::run() {
  const Uint64 freq = SDL_GetPerformanceFrequency();
  Uint64 last = SDL_GetPerformanceCounter();
  RefreshClock clock(Snes::kFrameRate);
  double reported = 0;  // (the display's refresh rate, asked for now and then: it can change)
  Uint64 askedAt = 0, paceLogged = 0;
  while (running) {
    // (then the buttons, as late as they can be read)
    g_lag.wait(cfg.lowLag, reported > 20 ? reported : clock.hz(), !inLauncher && game && game->levelLoading(), inLauncher);
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
      const float W = (float)video.width(), H = (float)video.height();
      switch (e.type) {
        case SDL_QUIT: running = false; break;
        case SDL_WINDOWEVENT:
          if (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED || e.window.event == SDL_WINDOWEVENT_RESIZED) {
            int w = 0, h = 0;
            SDL_GL_GetDrawableSize(window, &w, &h);
            video.resize(w, h);
          }
          break;
        case SDL_KEYDOWN:
        case SDL_KEYUP: {
          if (e.key.repeat) break;
          int vk = vkFromScancode(e.key.keysym.scancode);
          if (vk) input.onKey(vk, e.type == SDL_KEYDOWN);
          if (e.key.keysym.scancode != SDL_SCANCODE_AC_BACK && e.type == SDL_KEYDOWN) touchActive = false;
          break;
        }
        case SDL_CONTROLLERDEVICEADDED:
        case SDL_CONTROLLERDEVICEREMOVED: input.rescanDevices(); break;
        case SDL_CONTROLLERBUTTONDOWN: touchActive = false; break;
        case SDL_CONTROLLERAXISMOTION:
          if (std::abs(e.caxis.value) > 20000) touchActive = false;
          break;
        case SDL_FINGERDOWN:
          touchActive = true;
          touch.onDown((int64_t)e.tfinger.fingerId, e.tfinger.x * W, e.tfinger.y * H);
          break;
        case SDL_FINGERMOTION: touch.onMove((int64_t)e.tfinger.fingerId, e.tfinger.x * W, e.tfinger.y * H); break;
        case SDL_FINGERUP: touch.onUp((int64_t)e.tfinger.fingerId, e.tfinger.x * W, e.tfinger.y * H); break;
        case SDL_APP_WILLENTERBACKGROUND:
          // (Android may end the app while it's in the background: keep the game's saves and the settings)
          saveSram();
          cfg.save(configPath);
          touch.releaseAll();
          input.clearKeys();
          break;
        case SDL_APP_DIDENTERFOREGROUND:
          last = SDL_GetPerformanceCounter();
          clock.restart();
          askedAt = 0;
          audio.flush();
          setFrameRate(window);  // (the surface is new after a pause)
          break;
        default: break;
      }
    }
    if (!running) break;
    pollPick();
    pollArtPick();
    pollMsuAdd();
    Uint64 now = SDL_GetPerformanceCounter();
    double dt = (double)(now - last) / freq;
    last = now;
    if (!askedAt || now - askedAt > freq) {
      askedAt = now;
      const jint mhz = callActivityInt("displayRate");
      reported = mhz > 0 ? mhz / 1000.0 : 0;
    }
    const int frames = clock.pass(dt, reported);
    pacing.mode = kPaceVsync;
    pacing.hz = clock.hz();
    if (clock.perFrame() != pacing.perFrame || !paceLogged) {
      pacing.perFrame = clock.perFrame();
      // (now and then: passes that come and go can switch it many times a minute)
      if (!paceLogged || now - paceLogged > freq * 10) {
        paceLogged = now;
        logf("pacing: %.2f Hz (display %.2f), %d refreshes per frame (0 = uneven)", pacing.hz, reported, pacing.perFrame);
      }
    }
    if (cfg.pacingLog) {  // (display.pacing_log: every 5 s, pictures and game frames a second, the longest pass)
      pacing.logPasses++;
      pacing.logFrames += frames;
      pacing.dtHi = std::max(pacing.dtHi, dt);
      pacing.vbSeen[dt < 0.012 ? 0 : dt < 0.024 ? 1 : dt < 0.05 ? 2 : 3]++;
      const double t = (double)now / freq;
      if (t - pacing.logAt >= 5) {
        const double s = pacing.logAt > 0 ? t - pacing.logAt : 5;
        logf("pacing: %.1f pictures, %.1f game frames a second (display %.1f Hz), longest pass %.0f ms; under 12 ms %d, "
             "24 ms %d, 50 ms %d, over %d",
             pacing.logPasses / s, pacing.logFrames / s, reported, pacing.dtHi * 1000, pacing.vbSeen[0],
             pacing.vbSeen[1], pacing.vbSeen[2], pacing.vbSeen[3]);
        logf("lag: buttons read to picture shown %.1f ms, %s (work %.1f ms, room %.1f)", g_lag.lagMs(),
             g_lag.waiting() ? "waiting for the display" : g_lag.resting() ? "resting" : "not waiting", g_lag.workMs(),
             g_lag.roomMs());
        pacing.logAt = t;
        pacing.logPasses = pacing.logFrames = 0;
        pacing.dtHi = 0;
        std::fill(pacing.vbSeen, pacing.vbSeen + 4, 0);
      }
    }
    frame(dt, frames);
    render();
    g_lag.beforeSwap();
    video.present();
    g_lag.afterSwap();
  }
}

extern "C" int SDL_main(int, char*[]) {
  // (A new App each time: after Quit, Android keeps the process, and opening
  // the app again calls this again. The old one, kept, had been told to stop
  // (it closed at once) or crashed loading the ROM over its old game.)
  std::unique_ptr<App> app = std::make_unique<App>();
  g_app = app.get();
  int rc = 0;
  if (!app->init()) {
    rc = 1;
  } else {
    app->run();
  }
  app->shutdown();
  g_app = nullptr;
  return rc;
}
