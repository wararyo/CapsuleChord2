#include <M5Unified.h>
#include <vector>
#include <lvgl.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_pm.h>
#include <driver/gpio.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <soc/rtc_cntl_reg.h>

static const char* LOG_TAG = "Main";

static inline unsigned long esp_millis() {
    return (unsigned long)(esp_timer_get_time() / 1000ULL);
}

static inline void esp_pinMode(gpio_num_t pin, gpio_mode_t mode) {
    gpio_config_t io_conf = {};
    io_conf.pin_bit_mask = (1ULL << pin);
    io_conf.mode = mode;
    io_conf.pull_up_en = (mode == GPIO_MODE_INPUT) ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE;
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_conf.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&io_conf);
}

static inline int esp_digitalRead(gpio_num_t pin) {
    return gpio_get_level(pin);
}
#include "BLEMidi.h"
#include "BuildConfig.h"
#include "Chord.h"
#include "Scale.h"
#include "Keypad.h"
#include "KeyMap/KeyMap.h"
#include "SettingsStore.h"
#include "Output/MidiOutput.h"
#include "Tempo.h"
#include "ChordPipeline.h"
#include "LvglWrapper.h"
#include "Widget/lv_chordlabel.h"
#include "Widget/lv_battery.h"
#include "Widget/lv_tickframe.h"
#include "Widget/TempoDialog.h"
#include "App/AppManager.h"
#include "App/AppSequencer.h"
#include "App/AppBass.h"
#if CAPSULECHORD_INCLUDE_DEV_APPS
#include "App/AppAutoPlay.h"
#endif
#include "Widget/AppLauncher.h"
#include "Widget/PlayScreen.h"
#include "Widget/MenuScreen.h"
#include "I2CHandler.h"
#include "InactivityWatcher.h"
#include "LoopStats.h"
#include "BootProfile.h"
#include "LittleFSManager.h"
#include "Output/UsbComposite.h"
#include "Display/DisplayController.h"
#include "Dfs.h"
#include "Battery/BatteryMonitor.h"

#define GPIO_NUM_BACK GPIO_NUM_7
#define GPIO_NUM_HOME GPIO_NUM_5
#define GPIO_NUM_MENU GPIO_NUM_8

unsigned long lastLoopMillis = 0;

m5::Button_Class BtnBack;
m5::Button_Class BtnHome;
m5::Button_Class BtnMenu;

PlayScreen playScreen;
AppLauncher appLauncher;
MenuScreen menuScreen;

// BtnMenu短押し/長押し判定用フラグ
static bool btnMenuPressedForScaleChange = false;

// PlayScreen表示状態の管理用
bool shouldShowPlayScreen = true;

// USB開始の管理用
static bool usbAllowed = false;
static bool usbStarted = false;
void startUsb();

// DFS: メインタスクは処理中ずっと最大周波数を要求し、loop() の待ち時間だけ手放す（画面更新を遅くしない）
static esp_pm_lock_handle_t mainLoopPmLock = nullptr;

void update_battery() {
  if (playScreen.isShown()) {
    playScreen.updateBattery();
  }
}

void update_scale() {
  if (playScreen.isShown()) {
    playScreen.updateScale(Settings.performance.scale.get().toString().c_str());
  }
}

void update_tempo() {
  if (playScreen.isShown()) {
    playScreen.updateTempo();
  }
}

// PlayScreenの表示状態を管理する関数
void updatePlayScreenVisibility() {
  bool shouldShow = !appLauncher.getShown() && !menuScreen.getShown() && (App.getCurrentApp() == nullptr);
  
  if (shouldShow && !playScreen.isShown()) {
    // PlayScreenを表示する必要があり、現在非表示の場合
    playScreen.create();
    // UI状態を更新
    update_battery();
    update_scale();
    update_tempo();
  } else if (!shouldShow && playScreen.isShown()) {
    // PlayScreenを非表示にする必要があり、現在表示中の場合
    playScreen.del();
  }
}

void setup() {
#if CAPSULECHORD_ENABLE_INFO_LOG
  esp_log_level_set("*", ESP_LOG_INFO);
#endif

  // Knock の登録・解除・配送はこのタスク（setup/loop を実行するメインタスク）に限定する
  App.bindKnockOwnerTask();

  BootProf.begin();

  // 起動処理を最大周波数で行うため、DFS を有効にする前にロックを取る
  esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "mainLoop", &mainLoopPmLock);
  esp_pm_lock_acquire(mainLoopPmLock);
  Dfs.begin();

  auto m5cfg = M5.config();
  m5cfg.internal_imu = false;  // IMU は AppBall だけが使うので、表示時に I2C タスクで初期化する
  m5cfg.internal_rtc = false;  // 時刻は使わない
  m5cfg.internal_mic = false;
  m5cfg.internal_spk = false;  // I2S とアンプは OutputInternal が自前で初期化する
  m5cfg.external_display_value = 0;  // Port A はキーパッドが使うので外部ディスプレイを探しに行かない
  M5.begin(m5cfg);
  if (M5.getBoard() == m5::board_t::board_M5StackCoreS3) {
    // 省電力のため、未使用の LDO を切る。
    // AXP2101 REG 0x90 の ALDO3 / ALDO4 / BLDO1 / BLDO2。実測で約7mA減る。
    // ALDO2 は切ると画面が暗くなり、スピーカーアンプの再設定も効かなくなるので残す
    constexpr uint8_t unusedLdoBits = (1 << 2) | (1 << 3) | (1 << 4) | (1 << 5);
    M5.Power.Axp2101.bitOff(0x90, unusedLdoBits);
  }
  BootProf.mark("M5.begin");
  
  M5.Display.setRotation(M5.Display.getRotation() ^ 1);
  Lvgl.begin();
  BootProf.mark("Lvgl.begin");

  BtnHome.setHoldThresh(2500);
  BtnMenu.setHoldThresh(500);  // 500msでメニュー画面を開く
  Keypad.begin();
  BootProf.mark("Keypad.begin");

  ESP_LOGI(LOG_TAG, "Hello.");

  I2C.begin();

  Inactivity.begin();
  BootProf.mark("I2C/Inactivity.begin");

  // Mount LittleFS (used for settings and timbre loading)
  if (!mountLittleFS()) {
    ESP_LOGW(LOG_TAG, "LittleFS mount failed. Settings will use defaults.");
  }
  BootProf.mark("mountLittleFS");

  // Migrate from legacy settings.json if exists
  Settings.migrateFromLegacy();

  // Load settings from LittleFS (each category)
  Settings.loadAll();
  BootProf.mark("Settings load");

  // 画面まわりの初期化（明るさ反映と設定変更購読）
  Display.begin();

  // Keymap initialization
  KeyMap::setCurrentKeyMap(KeyMap::getAvailableKeyMaps()[0]);

  // Register keymap as the bottom-level event listener
  Keypad.addKeyEventListener(KeyMap::getCurrentKeyMap());

  // 3ボタン
  esp_pinMode(GPIO_NUM_BACK, GPIO_MODE_INPUT);
  esp_pinMode(GPIO_NUM_HOME, GPIO_MODE_INPUT);
  esp_pinMode(GPIO_NUM_MENU, GPIO_MODE_INPUT);
  BootProf.mark("Display/KeyMap/GPIO");

  // 保存された出力先を初期化（不正値は initializeOutput 内で Internal にフォールバック）
  Output.initializeOutput(static_cast<OutputType>(Settings.output.outputTarget.get()));
  BootProf.mark("Output (rest)");

  // Tempo の Tick 配送タスク／キューを初期化する。
  // これ以降に登録される onTick リスナーは、Tmr Svc ではなく専用タスク上で実行される。
  Tempo.begin();
  BootProf.mark("Tempo.begin");

  // PlayScreen UI の初期化（内部でコード/テンポのコールバックも登録される）
  playScreen.create();

  // 初期UI状態の更新
  update_battery();
  update_scale();
  update_tempo();
  BootProf.mark("playScreen.create");

  // USBはHOMEボタンを押しながら起動したときは開始しない（ESP USB-JTAG 経由で書き込むため）。
  // それ以外は USB 給電を検出した時点で loop() から開始する。電池駆動中は開始しない（省電力）
  usbAllowed = esp_digitalRead(GPIO_NUM_HOME) != 0;

  // キーパッドLED全体輝度の設定購読（Keypad.begin()はSettings.loadAll()前に
  // 呼ばれているため、購読セットアップはここで行う必要がある）
  vTaskDelay(pdMS_TO_TICKS(100)); // 意図せずまぶしく光ってしまう問題を回避するために少し待つ
  Keypad.subscribeBrightnessSetting();
}

void startUsb() {
  // Initialize USB CDC/MIDI composite device for USB CDC logging
  // MIDI output is still only active when USB MIDI is selected as output
  UsbComposite::begin();
  UsbComposite::initConsole();  // Redirect ESP_LOG to USB CDC
  UsbComposite::startMidiDrainTask();  // Start background task to drain MIDI input
}

void loop()
{
  // M5.update()とKeypad.update()はI2Cスレッドで処理される
  // Knock の配送はメインループに集約する。非表示時も無操作判定より先に処理する。
  App.processPendingKnocks();
  
  unsigned long ms = esp_millis();
  BtnBack.setRawState(ms, esp_digitalRead(GPIO_NUM_BACK) == 0);
  BtnHome.setRawState(ms, esp_digitalRead(GPIO_NUM_HOME) == 0);
  BtnMenu.setRawState(ms, esp_digitalRead(GPIO_NUM_MENU) == 0);

  // 物理ボタンが押されている間は無操作タイマをリセット
  if (BtnBack.isPressed() || BtnHome.isPressed() || BtnMenu.isPressed()) {
    Inactivity.notify();
  }

  // 無操作ステージに応じて画面 dim / シャットダウン要求
  static auto prevInactivityStage = InactivityWatcher::Stage::Active;
  auto inactivityStage = Inactivity.getStage();
  if (inactivityStage != prevInactivityStage) {
    if (inactivityStage == InactivityWatcher::Stage::Active) {
      Display.restore();
      Keypad.restoreBrightness();
    } else if (inactivityStage == InactivityWatcher::Stage::Dimmed) {
      Display.dim();
      Keypad.dimBrightness();
    }
    prevInactivityStage = inactivityStage;
  }
  if (inactivityStage == InactivityWatcher::Stage::ShouldShutdown) {
    I2C.requestShutdown();
  }

  // BtnBack: メニュー画面が開いていれば閉じる、そうでなければスケールキー変更
  if (BtnBack.wasPressed())
  {
    if (menuScreen.getShown()) {
      menuScreen.del();
    } else {
      Scale newScale = Settings.performance.scale.get();
      if(newScale.key > 0) newScale.key--;
      else newScale.key = 11;
      Settings.performance.scale.set(newScale);
      update_scale();
      Output.Internal.NoteOn(60 + Settings.performance.scale.get().key, 100, 0);
    }
  }
  if (BtnBack.wasReleased() && !menuScreen.getShown())
  {
    Output.Internal.NoteOff(60 + Settings.performance.scale.get().key, 0, 0);
  }

  // BtnMenu: 押下開始を記録
  if (BtnMenu.wasPressed())
  {
    btnMenuPressedForScaleChange = true;
  }

  // BtnMenu長押し: メニュー画面を開く
  if (BtnMenu.wasHold())
  {
    btnMenuPressedForScaleChange = false;  // スケール変更をキャンセル
    if (!menuScreen.getShown()) {
      // 他のUIを閉じてからメニューを開く
      if (playScreen.getTempoDialog().getShown()) {
        playScreen.getTempoDialog().del();
      }
      if (appLauncher.getShown()) {
        appLauncher.del();
      }
      if (App.getCurrentApp() != nullptr) {
        App.hideApp();
      }
      menuScreen.create();
    }
  }

  // BtnMenu短押しリリース: スケールキー変更（既存動作）
  if (BtnMenu.wasReleased() && btnMenuPressedForScaleChange)
  {
    if (!menuScreen.getShown()) {
      Scale newScale = Settings.performance.scale.get();
      if(newScale.key < 11) newScale.key++;
      else newScale.key = 0;
      Settings.performance.scale.set(newScale);
      update_scale();
      Output.Internal.NoteOn(60 + Settings.performance.scale.get().key, 100, 0);
    }
    btnMenuPressedForScaleChange = false;
  }
  if (BtnMenu.wasReleased() && !menuScreen.getShown())
  {
    Output.Internal.NoteOff(60 + Settings.performance.scale.get().key, 0, 0);
  }

  // USB給電を検出したらUSBを開始する
  if (usbAllowed && !usbStarted && I2C.isVbusPresent()) {
    startUsb();
    usbStarted = true;
  }

  // 予約された出力先切替を反映
  Output.applyPendingChange();

  // 出力デバイスの更新（ヘッドフォン検出など）
  Output.getCurrentOutput()->update();

  // 電池残量の表示を、I2C スレッドの推定値が変わったときに更新する
  static int shownBatteryLevel = -1;
  static bool shownBatteryCharging = false;
  int batteryLevel = Battery.getLevel();
  bool batteryCharging = Battery.isCharging();
  if (batteryLevel != shownBatteryLevel || batteryCharging != shownBatteryCharging) {
    update_battery();
    shownBatteryLevel = batteryLevel;
    shownBatteryCharging = batteryCharging;
  }
#if CAPSULECHORD_INCLUDE_DEV_APPS
  // ホームボタン長押しでシーケンサー&ベース有効化 + 自動演奏開始 (展示用機能)
  if (BtnHome.wasHold()) {
    // 1. シーケンサーアプリとベースアプリを有効にする
    AppSequencer* sequencerApp = nullptr;
    AppBass* bassApp = nullptr;
    AppAutoPlay* autoPlayApp = nullptr;
    
    for (const auto& app : App.apps) {
      if (strcmp(app->getAppName(), "シーケンサー") == 0) {
        sequencerApp = static_cast<AppSequencer*>(app.get());
      } else if (strcmp(app->getAppName(), "ベース") == 0) {
        bassApp = static_cast<AppBass*>(app.get());
      } else if (strcmp(app->getAppName(), "自動演奏") == 0) {
        autoPlayApp = static_cast<AppAutoPlay*>(app.get());
      }
    }
    
    if (sequencerApp && bassApp && autoPlayApp) {
      if (autoPlayApp->getActive())
      {
          autoPlayApp->onDeactivate();
      }
      else
      {
        // シーケンサーアプリを有効化
        if (!sequencerApp->getActive()) {
          sequencerApp->onActivate();
        }
        
        // ベースアプリを有効化
        if (!bassApp->getActive()) {
          bassApp->onActivate();
        }
        
        // 2. シーケンサーのパターンをアコギにする
        sequencerApp->setGuitarPattern();
        
        // 3. 自動再生アプリを開く
        // App.launchApp(autoPlayApp);
        
        // 4. 再生を開始する
        if (!autoPlayApp->getActive()) {
          autoPlayApp->onActivate();
        }
      }
    }
  }
#endif

  // ホームボタンを押したらアプリ一覧
  if (BtnHome.wasPressed()) {
    if (playScreen.getTempoDialog().getShown()) {
      playScreen.getTempoDialog().del();
    }
    else if (menuScreen.getShown())
    {
      menuScreen.del();
    }
    else if (App.getCurrentApp() != nullptr)
    {
      App.hideApp();
    } else if (appLauncher.getShown())
    {
      appLauncher.del();
    }
    else
    {
      appLauncher.create();
    }
  }

  // UI更新
  updatePlayScreenVisibility();
  
  if (appLauncher.getShown()) {
    appLauncher.update();
  }
  if (menuScreen.getShown()) {
    menuScreen.update();
  }
  AppBase* currentApp = App.getCurrentApp();
  if (currentApp != nullptr) {
    currentApp->onUpdateGui();
  }
  playScreen.update();
  MainLoopStats.beginLvgl();
  lv_task_handler();
  MainLoopStats.endLvgl();

#if CAPSULECHORD_ENABLE_BOOT_PROFILE
  // 起動計測: 最初の描画が終わった時点で一度だけ結果を出す
  static bool bootProfileReported = false;
  if (!bootProfileReported) {
    BootProf.mark("first lv_task_handler");
    BootProf.report();
    bootProfileReported = true;
  }
#endif

  // 設定の遅延保存（dirty flagがtrueのカテゴリのみ保存）
  static unsigned long lastSaveCheck = 0;
  if (esp_millis() - lastSaveCheck > 5000) {  // 5秒間隔
    Settings.saveIfDirty();
    lastSaveCheck = esp_millis();
  }

  // 5ms間隔でループ（vTaskDelayでIDLEタスクに実行機会を与える）。
  // 減光中は周期を伸ばし、その間 light sleep に入れるようにする。
  // 処理が周期以上かかった場合も最低 1 tick 待つ。待たないと優先度の低い IDLE1 が
  // 実行されず、描画が重い状態が 5 秒続くと Task WDT が発生する。
  unsigned long now = esp_millis();
  unsigned long elapsed = now - lastLoopMillis;
  bool lowPower = Inactivity.isLowPower();
  unsigned long interval = lowPower ? InactivityWatcher::kLowPowerLoopIntervalMs : 5;
  if (lowPower) {
    // LVGL の flush は startWrite() したまま SPI バスを占有し続ける。占有中は SPI ドライバが
    // APB の PM ロックを持つので light sleep に入れない。減光中は転送を終えてバスを手放す
    // （次の flush で startWrite() し直す）
    M5.Display.waitDisplay();
    while (M5.Display.getStartCount() > 0) M5.Display.endWrite();
  }
  MainLoopStats.recordLoop(now, elapsed);
  esp_pm_lock_release(mainLoopPmLock);
  vTaskDelay(elapsed < interval ? pdMS_TO_TICKS(interval - elapsed) : 1);
  esp_pm_lock_acquire(mainLoopPmLock);
  lastLoopMillis = esp_millis();
}

// ESP-IDF entry point
extern "C" void app_main(void) {
  setup();
  while (true) {
    loop();
  }
}
