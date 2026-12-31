#include <NimBLEDevice.h>
#include <NimBLEHIDDevice.h>
#include <Preferences.h>

// ---------------------------------------------------------------------------
// Layer BLE: custom service for sending button events to the application. All
// actions (shortcuts, text, media, Home Assistant, launch app, bash) are
// executed BY THE APPLICATION — whether over USB serial or over BLE — so that
// cable and Bluetooth modes stay consistent. The firmware only sends text lines
// identical to those the application used to parse from serial.
//
// The same command protocol is accepted on both transports: the application can
// talk to the pad over USB serial or by writing to the RX characteristic.
//
// The UUIDs below are unique to this project: the first four octets of the
// service UUID spell "octo" in ASCII, so the application can recognise the pad
// from its Bluetooth advertisement regardless of the user-configured name.
// ---------------------------------------------------------------------------
#define SERVICE_UUID "6f63746f-7061-4430-8001-000000000001"
#define TX_CHAR_UUID "6f63746f-7061-4430-8001-000000000002"
#define RX_CHAR_UUID "6f63746f-7061-4430-8001-000000000003"

// Identity / naming. The brand tag is what the application uses to confirm it
// is an OctoPad and learn the user-configured name. The name lives in NVS and
// can be anything — the app finds the pad by its OctoPad signature, not a name.
#include "firmware_version.h"
#include "ota.h"
#define DEVICE_BRAND "OCTOPAD"
#define DEFAULT_DEVICE_NAME "OctoPad"
#define MAX_DEVICE_NAME_LEN 24

// Timing defaults. These can be changed at runtime by the application with the
// `TIMING:<debounce>,<click>,<hold>` command and are persisted in NVS.
#define DEFAULT_DEBOUNCE_MS 25
#define DEFAULT_CLICK_TIMEOUT_MS 250
#define DEFAULT_HOLD_TIMEOUT_MS 450

const uint8_t buttonPins[] = {20, 9, 2, 1, 21, 10, 3, 0};
const uint8_t BUTTON_COUNT = sizeof(buttonPins) / sizeof(buttonPins[0]);
const uint8_t MODE_BUTTON = 0;          // Button 1 toggles the layer / host
const uint8_t PAIR_CHORD_BUTTON = 1;    // B1 + B2 held 3s enters pairing mode
const uint8_t FORGET_CHORD_BUTTON = 7;  // B1 + B8 held 5s forgets all bonds
const uint8_t LED_PIN = 4;              // On-board LED (active-high)

#define PAIRING_HOLD_MS 3000
#define FORGET_HOLD_MS 5000
#define PAIRING_WINDOW_MS 60000
#define AUTH_TIMEOUT_MS 5000

enum MacroMode { DESKTOP_MODE, HOME_ASSISTANT_MODE };
enum ButtonEvent { NONE, SINGLE_CLICK, DOUBLE_CLICK, HOLD };
enum ChordState { CHORD_NONE, CHORD_PAIR, CHORD_FORGET };
// Which transport carries button events. AUTO = both (the app arbitrates),
// USB/BLE = only that transport (the app still gets replies on both).
enum LinkPolicy { LINK_AUTO, LINK_USB, LINK_BLE };

// Runtime-adjustable timings (persisted in NVS).
uint16_t debounceMs = DEFAULT_DEBOUNCE_MS;
uint16_t clickTimeoutMs = DEFAULT_CLICK_TIMEOUT_MS;
uint16_t holdTimeoutMs = DEFAULT_HOLD_TIMEOUT_MS;

MacroMode currentMode = DESKTOP_MODE;
LinkPolicy currentLink = LINK_AUTO;

String deviceName = DEFAULT_DEVICE_NAME;

// Non-blocking LED feedback state machine.
uint8_t ledTogglesRemaining = 0;
unsigned long ledNextToggleAt = 0;

NimBLEServer* pServer = nullptr;
NimBLECharacteristic* pTx = nullptr;
Preferences prefs;
String rxLine;  // command accumulator for the non-blocking serial reader

struct Button {
  uint8_t pin;
  bool lastRawState;
  bool stableState;
  unsigned long lastDebounceTime;

  uint8_t clickCount;
  unsigned long lastReleaseTime;  // Button release time (double-click detection direction)
  unsigned long lastPressTime;    // Button press time (HOLD detection direction)
  bool holdReported;
  bool isPressed;
};

Button buttons[BUTTON_COUNT];
ChordState activeChord = CHORD_NONE;
unsigned long chordStartMs = 0;
bool chordTriggered = false;
bool suppressRelease[BUTTON_COUNT] = {false};

// Identity line sent over serial and Bluetooth so the application can confirm
// the device is an OctoPad and learn the user-configured name:
//   HELLO:OCTOPAD:<device-name>:v<firmware-version>
String helloLine();
void respond(const String& s);
void bleSend(const String& s);
void applyDeviceName();
void processCommand(const String& l);
void blinkLED(uint8_t count);
void switchHost(uint8_t target);
void updateBleAdvertising();
void enterPairingMode(bool replaceSlot);
void exitPairingMode(const char* notice);
void forgetAllBonds();
bool isAuthorizedPeer(NimBLEConnInfo& connInfo);
bool hostSlotSet(uint8_t slot);
NimBLEAddress hostAddress(uint8_t slot);
int hostIndexOf(const NimBLEAddress& addr);
void rememberBond(uint8_t slot, const NimBLEAddress& addr);
void saveSettings();

// --- Standalone HID mode ---------------------------------------------------
// The pad can work as a plain BLE keyboard when the application is not
// running. The app pushes one compact action per trigger slot; if no app is
// connected the firmware replays it itself. Actions that need the app (Home
// Assistant, long/non-ASCII text, launch-app) are refused with a 5-blink LED.
#define ACTION_TEXT_MAX 64
#define APP_PING_TIMEOUT_MS 8000

// Two hosts: each paired machine owns one keymap. Switching between them keeps
// the other machine's Bluetooth untouched (only the live link is dropped).
#define HOST_SLOT_COUNT 2
#define HOST_SWITCH_NEXT 0xFF

enum StoredActionType : uint8_t {
  SA_NONE = 0,
  SA_TEXT = 1,
  SA_SHORTCUT = 2,
  SA_VOL_UP = 3,
  SA_VOL_DOWN = 4,
  SA_VOL_MUTE = 5,
  SA_SCREENSHOT = 6,
  SA_LOCK = 7,
  SA_TERMINAL = 8,
  SA_APP_ONLY = 9,
  SA_HOME_ASSISTANT = 10,
  SA_MEDIA_PLAY = 11,
  SA_MEDIA_NEXT = 12,
  SA_MEDIA_PREV = 13,
  SA_HOST_SWITCH = 14,
  SA_SCREENSHOT_WIN = 15,
  SA_TERMINAL_WIN = 16
};

struct StoredAction {
  uint8_t type;
  uint8_t mods;
  uint8_t key;
  uint8_t len;
  char text[ACTION_TEXT_MAX];
};

NimBLEHIDDevice* pHid = nullptr;
NimBLECharacteristic* pHidKeyboard = nullptr;
NimBLECharacteristic* pHidConsumer = nullptr;

volatile bool appViaBle = false;      // the app subscribed to the TX characteristic
volatile uint16_t appBleHandle = 0xFFFF;
volatile bool hidHostReady = false;   // a host subscribed to the HID reports
volatile bool pairingMode = false;    // open for 60s via B1+B2 hold or PAIR
volatile unsigned long pairingStartedAt = 0;
volatile bool bleLinkAuthed = false;  // connected peer is bonded + encrypted for currentHost
volatile uint16_t pendingAuthHandle = 0xFFFF;
volatile unsigned long pendingAuthSince = 0;
// Capabilities the app switched on with CAPS: for this connection. Cleared when
// the app goes away, so an app that never asks gets the classic behaviour.
volatile bool capPadType = false;     // pad types text/shortcut actions itself
unsigned long lastAppPing = 0;

// Two copies: the app fills staging and only ACTSAVE commits it, so an
// interrupted sync never leaves half a keymap on the pad. Index 0 is the host,
// so each paired machine has its own Desktop/HA layers.
StoredAction activeActions[HOST_SLOT_COUNT][2][BUTTON_COUNT][3];
StoredAction stagingActions[HOST_SLOT_COUNT][2][BUTTON_COUNT][3];

// Active host slot and the identity address of the bond that owns each slot.
// The address is 6 bytes + 1 type byte; type 0xFF marks an empty slot.
uint8_t currentHost = 0;
uint8_t hostAddr[HOST_SLOT_COUNT][7];

// Keyboard (report ID 1) + consumer control (report ID 2).
const uint8_t HID_REPORT_MAP[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x01,
    0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00,
    0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x95, 0x01, 0x75, 0x08, 0x81, 0x01,
    0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65,
    0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00,
    0xC0,
    0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x02,
    0x15, 0x00, 0x26, 0xFF, 0x03, 0x19, 0x00, 0x2A,
    0xFF, 0x03, 0x75, 0x10, 0x95, 0x01, 0x81, 0x00,
    0xC0};

bool appPresent();
void loadActions();
void saveActions();
void runLocalAction(uint8_t mode, uint8_t button, uint8_t trigger);

class ServerCallbacks : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer* server, NimBLEConnInfo& connInfo) override {
    // Never advertise while a peer is connected.
    NimBLEDevice::stopAdvertising();

    NimBLEAddress idAddr = connInfo.getIdAddress();
    NimBLEAddress peer = idAddr.isNull() ? connInfo.getAddress() : idAddr;
    int matched = hostIndexOf(peer);
    if (matched < 0) {
      matched = hostIndexOf(connInfo.getAddress());
    }

    if (pairingMode) {
      // Keep the other known host from grabbing the active slot's pairing window.
      if (matched >= 0 && matched != currentHost) {
        server->disconnect(connInfo);
        return;
      }
      bleLinkAuthed = false;
      pendingAuthHandle = 0xFFFF;
      return;
    }

    // Outside pairing mode, empty slots accept no connections and only the
    // active slot's bonded host may attach.
    if (!hostSlotSet(currentHost) || (matched >= 0 && matched != currentHost)) {
      server->disconnect(connInfo);
      return;
    }

    // Wait for encryption + bonding verification before sending HELLO or events.
    bleLinkAuthed = false;
    pendingAuthHandle = connInfo.getConnHandle();
    pendingAuthSince = millis();
  }
  void onDisconnect(NimBLEServer* server, NimBLEConnInfo& connInfo, int reason) override {
    appViaBle = false;
    appBleHandle = 0xFFFF;
    hidHostReady = false;
    capPadType = false;
    bleLinkAuthed = false;
    pendingAuthHandle = 0xFFFF;
    updateBleAdvertising();
  }
  void onAuthenticationComplete(NimBLEConnInfo& connInfo) override {
    if (!connInfo.isEncrypted() || !connInfo.isBonded()) {
      if (pServer != nullptr) {
        pServer->disconnect(connInfo);
      }
      return;
    }
    NimBLEAddress idAddr = connInfo.getIdAddress();
    if (idAddr.isNull()) {
      idAddr = connInfo.getAddress();
    }
    if (pairingMode) {
      if (hostIndexOf(idAddr) >= 0) {
        // A known host already owns the other slot: reject it.
        if (pServer != nullptr) {
          pServer->disconnect(connInfo);
        }
        return;
      }
      rememberBond(currentHost, idAddr);
      pairingMode = false;
      pairingStartedAt = 0;
      pendingAuthHandle = 0xFFFF;
      bleLinkAuthed = true;
      digitalWrite(LED_PIN, (currentMode == DESKTOP_MODE) ? HIGH : LOW);
      respond(String("PAIR:OK:") + String(currentHost + 1));
      bleSend(helloLine());
      blinkLED(2);
      return;
    }

    // Outside pairing mode, reject any peer that does not match the active slot
    // (defends against unauthorized repeat pairing).
    if (!hostSlotSet(currentHost) ||
        !(hostAddress(currentHost) == idAddr ||
          hostAddress(currentHost) == connInfo.getAddress())) {
      NimBLEDevice::deleteBond(idAddr);
      if (pServer != nullptr) {
        pServer->disconnect(connInfo);
      }
      return;
    }

    pendingAuthHandle = 0xFFFF;
    bleLinkAuthed = true;
    bleSend(helloLine());
  }
};

// The application marks itself present by subscribing to the TX notifications;
// the OS HID host marks itself present by subscribing to the keyboard report.
class AppLinkCallbacks : public NimBLECharacteristicCallbacks {
  void onSubscribe(NimBLECharacteristic* characteristic, NimBLEConnInfo& connInfo,
                   uint16_t subValue) override {
    if (subValue != 0) {
      if (!isAuthorizedPeer(connInfo)) {
        return;
      }
      appViaBle = true;
      appBleHandle = connInfo.getConnHandle();
    } else if (appBleHandle == connInfo.getConnHandle()) {
      appViaBle = false;
      appBleHandle = 0xFFFF;
    }
  }
};

class HidReportCallbacks : public NimBLECharacteristicCallbacks {
  void onSubscribe(NimBLECharacteristic* characteristic, NimBLEConnInfo& connInfo,
                   uint16_t subValue) override {
    if (subValue != 0 && !isAuthorizedPeer(connInfo)) {
      return;
    }
    hidHostReady = subValue != 0;
  }
};

// Commands can also be sent over Bluetooth by writing to the RX characteristic.
class CommandCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* characteristic, NimBLEConnInfo& connInfo) override {
    if (!isAuthorizedPeer(connInfo)) {
      return;
    }
    String value = String(characteristic->getValue().c_str());
    value.trim();
    if (value.length() > 0) {
      processCommand(value);
    }
  }
};

String helloLine() {
  return String("HELLO:") + DEVICE_BRAND + ":" + deviceName + ":v" + FIRMWARE_VERSION;
}

// Reply on both transports; whichever link delivered the command (USB or BLE)
// gets the answer, the other one simply ignores it.
void respond(const String& s) {
  Serial.println(s);
  bleSend(s);
}

void loadSettings() {
  prefs.begin("mp", true);
  uint8_t storedMode = prefs.getUChar("mode", 0);
  uint8_t storedLink = prefs.getUChar("link", 0);
  currentHost = prefs.getUChar("host", 0);
  debounceMs = prefs.getUShort("deb", DEFAULT_DEBOUNCE_MS);
  clickTimeoutMs = prefs.getUShort("clk", DEFAULT_CLICK_TIMEOUT_MS);
  holdTimeoutMs = prefs.getUShort("hld", DEFAULT_HOLD_TIMEOUT_MS);
  String stored = prefs.getString("name", DEFAULT_DEVICE_NAME);
  for (uint8_t i = 0; i < HOST_SLOT_COUNT; i++) {
    memset(hostAddr[i], 0, sizeof(hostAddr[i]));
    hostAddr[i][6] = 0xFF;
    String key = String("h") + String(i);
    if (prefs.getBytes(key.c_str(), hostAddr[i], 7) != 7) {
      hostAddr[i][6] = 0xFF;
    }
  }
  prefs.end();

  if (currentHost >= HOST_SLOT_COUNT) {
    currentHost = 0;
  }
  currentMode = (storedMode == 1) ? HOME_ASSISTANT_MODE : DESKTOP_MODE;
  currentLink = (storedLink == 1) ? LINK_USB
                 : (storedLink == 2) ? LINK_BLE : LINK_AUTO;

  stored.trim();
  if (stored.length() == 0 || stored.length() > MAX_DEVICE_NAME_LEN) {
    stored = DEFAULT_DEVICE_NAME;
  }
  deviceName = stored;
}

void saveSettings() {
  prefs.begin("mp", false);
  prefs.putUChar("mode", currentMode == HOME_ASSISTANT_MODE ? 1 : 0);
  prefs.putUChar("link", currentLink == LINK_USB ? 1 : currentLink == LINK_BLE ? 2 : 0);
  prefs.putUChar("host", currentHost);
  prefs.putUShort("deb", debounceMs);
  prefs.putUShort("clk", clickTimeoutMs);
  prefs.putUShort("hld", holdTimeoutMs);
  prefs.putString("name", deviceName);
  for (uint8_t i = 0; i < HOST_SLOT_COUNT; i++) {
    String key = String("h") + String(i);
    prefs.putBytes(key.c_str(), hostAddr[i], 7);
  }
  prefs.end();
}

void loadActions() {
  prefs.begin("mp", true);
  size_t stored = prefs.getBytesLength("acts");
  memset(activeActions, 0, sizeof(activeActions));
  if (stored == sizeof(activeActions)) {
    prefs.getBytes("acts", activeActions, stored);
  } else if (stored == sizeof(activeActions[0])) {
    // 2.7 layout [mode][button][trigger] belongs to host 0; host 1 starts empty.
    prefs.getBytes("acts", activeActions, stored);
  }
  prefs.end();
  memcpy(stagingActions, activeActions, sizeof(activeActions));
}

void saveActions() {
  prefs.begin("mp", false);
  prefs.putBytes("acts", activeActions, sizeof(activeActions));
  prefs.end();
}

// --- Host slots -------------------------------------------------------------
bool hostSlotSet(uint8_t slot) {
  return slot < HOST_SLOT_COUNT && hostAddr[slot][6] != 0xFF;
}

NimBLEAddress hostAddress(uint8_t slot) {
  // Stored in NimBLE's native byte order (getVal). The (bytes, type)
  // constructor would reverse it, and the whitelist would lock the host out.
  ble_addr_t raw;
  raw.type = hostAddr[slot][6];
  memcpy(raw.val, hostAddr[slot], sizeof(raw.val));
  return NimBLEAddress(raw);
}

int hostIndexOf(const NimBLEAddress& addr) {
  if (addr.isNull()) {
    return -1;
  }
  for (uint8_t slot = 0; slot < HOST_SLOT_COUNT; slot++) {
    if (hostSlotSet(slot) && hostAddress(slot) == addr) {
      return slot;
    }
  }
  return -1;
}

void rememberBond(uint8_t slot, const NimBLEAddress& addr) {
  if (slot >= HOST_SLOT_COUNT || addr.isNull()) {
    return;
  }
  const uint8_t* val = addr.getVal();
  if (val == nullptr) {
    return;
  }
  memcpy(hostAddr[slot], val, 6);
  hostAddr[slot][6] = addr.getType();
  saveSettings();
}

void resetWhitelist() {
  while (NimBLEDevice::getWhiteListCount() > 0) {
    NimBLEDevice::whiteListRemove(NimBLEDevice::getWhiteListAddress(0));
  }
}

void disconnectAllClients() {
  if (pServer == nullptr) {
    return;
  }
  for (uint16_t handle : pServer->getPeerDevices()) {
    pServer->disconnect(handle);
  }
}

bool isAuthorizedPeer(NimBLEConnInfo& connInfo) {
  if (!connInfo.isBonded() || !connInfo.isEncrypted() || !hostSlotSet(currentHost)) {
    return false;
  }
  NimBLEAddress idAddr = connInfo.getIdAddress();
  if (idAddr.isNull()) {
    idAddr = connInfo.getAddress();
  }
  NimBLEAddress expected = hostAddress(currentHost);
  return expected == idAddr || expected == connInfo.getAddress();
}

// 3-state BLE advertising machine:
// 1. Pairing mode: general discoverable, unfiltered (until bond or 60s timeout).
// 2. Connected (outside pairing): radio silent (never advertise while connected).
// 3. Bonded active slot, idle: non-discoverable, scan+connect whitelisted.
// 4. Empty active slot, idle: radio silent (requires B1+B2 hold or PAIR).
void updateBleAdvertising() {
  NimBLEDevice::stopAdvertising();
  resetWhitelist();
  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  if (adv == nullptr) {
    return;
  }
  if (pairingMode) {
    if (pServer != nullptr && pServer->getConnectedCount() > 0) {
      return;
    }
    adv->setDiscoverableMode(BLE_GAP_DISC_MODE_GEN);
    adv->setScanFilter(false, false);
    adv->refreshAdvertisingData();
    adv->start(0);
    return;
  }
  if (pServer != nullptr && pServer->getConnectedCount() > 0) {
    return;
  }
  if (hostSlotSet(currentHost)) {
    NimBLEDevice::whiteListAdd(hostAddress(currentHost));
    adv->setDiscoverableMode(BLE_GAP_DISC_MODE_NON);
    adv->setScanFilter(true, true);
    adv->refreshAdvertisingData();
    adv->start(0);
  }
}

void enterPairingMode(bool replaceSlot) {
  appViaBle = false;
  appBleHandle = 0xFFFF;
  hidHostReady = false;
  capPadType = false;
  bleLinkAuthed = false;
  pendingAuthHandle = 0xFFFF;
  disconnectAllClients();
  if (replaceSlot && hostSlotSet(currentHost)) {
    NimBLEDevice::deleteBond(hostAddress(currentHost));
    memset(hostAddr[currentHost], 0, sizeof(hostAddr[currentHost]));
    hostAddr[currentHost][6] = 0xFF;
    saveSettings();
  }
  pairingMode = true;
  pairingStartedAt = millis();
  updateBleAdvertising();
  respond(String("PAIR:ON:") + String(currentHost + 1));
}

void exitPairingMode(const char* notice) {
  if (!pairingMode) {
    return;
  }
  pairingMode = false;
  pairingStartedAt = 0;
  if (!bleLinkAuthed) {
    disconnectAllClients();
  }
  digitalWrite(LED_PIN, (currentMode == DESKTOP_MODE) ? HIGH : LOW);
  updateBleAdvertising();
  if (notice != nullptr) {
    respond(notice);
  }
}

void forgetAllBonds() {
  pairingMode = false;
  pairingStartedAt = 0;
  appViaBle = false;
  appBleHandle = 0xFFFF;
  hidHostReady = false;
  capPadType = false;
  bleLinkAuthed = false;
  pendingAuthHandle = 0xFFFF;
  disconnectAllClients();
  NimBLEDevice::deleteAllBonds();
  for (uint8_t i = 0; i < HOST_SLOT_COUNT; i++) {
    memset(hostAddr[i], 0, sizeof(hostAddr[i]));
    hostAddr[i][6] = 0xFF;
  }
  currentHost = 0;
  saveSettings();
  digitalWrite(LED_PIN, (currentMode == DESKTOP_MODE) ? HIGH : LOW);
  updateBleAdvertising();
  respond("FORGET:OK");
  blinkLED(4);
}

void switchHost(uint8_t target) {
  if (target == HOST_SWITCH_NEXT) {
    target = (currentHost + 1) % HOST_SLOT_COUNT;
  }
  if (target >= HOST_SLOT_COUNT) {
    respond("HOST:ERR");
    return;
  }
  if (pairingMode) {
    pairingMode = false;
    pairingStartedAt = 0;
    digitalWrite(LED_PIN, (currentMode == DESKTOP_MODE) ? HIGH : LOW);
  }
  if (target == currentHost) {
    respond(String("HOST:OK:") + String(currentHost + 1));
    updateBleAdvertising();
    return;
  }
  currentHost = target;
  saveSettings();
  respond(String("HOST:OK:") + String(currentHost + 1));
  // Drop the host we just left so its clicks cannot land on the inactive OS.
  disconnectAllClients();
  updateBleAdvertising();
}

void setupBLE() {
  NimBLEDevice::init(deviceName.c_str());
  NimBLEDevice::setMTU(517);
  NimBLEDevice::setSecurityAuth(true, false, true);
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);
  pServer = NimBLEDevice::createServer();
  pServer->setCallbacks(new ServerCallbacks());
  pServer->advertiseOnDisconnect(false);

  NimBLEService* svc = pServer->createService(SERVICE_UUID);
  pTx = svc->createCharacteristic(
      TX_CHAR_UUID,
      NIMBLE_PROPERTY::NOTIFY | NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::READ_ENC);
  pTx->setCallbacks(new AppLinkCallbacks());
  NimBLECharacteristic* pRx = svc->createCharacteristic(
      RX_CHAR_UUID,
      NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR | NIMBLE_PROPERTY::WRITE_ENC);
  pRx->setCallbacks(new CommandCallbacks());
  svc->start();

  // Expose the identity line as the TX characteristic's initial value so the
  // application can read it straight after connecting (requires encryption).
  String hello = helloLine();
  pTx->setValue((const uint8_t*)hello.c_str(), hello.length());

  // HID keyboard + consumer control (report IDs 1 and 2). The host pairs with
  // the pad; the custom service stays available to the app on the same radio.
  pHid = new NimBLEHIDDevice(pServer);
  pHid->setManufacturer("OctoPad");
  pHid->setPnp(0x02, 0x1915, 0x5201, 0x0100);
  pHid->setHidInfo(0x00, 0x02);
  pHid->setReportMap((uint8_t*)HID_REPORT_MAP, sizeof(HID_REPORT_MAP));
  pHidKeyboard = pHid->getInputReport(1);
  pHidConsumer = pHid->getInputReport(2);
  pHidKeyboard->setCallbacks(new HidReportCallbacks());
  pHid->setBatteryLevel(100);

  ota::setup(pServer);  // after HID, so its attribute handles stay put

  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  adv->addServiceUUID(SERVICE_UUID);
  adv->addServiceUUID(pHid->getHidService()->getUUID());
  adv->setAppearance(HID_KEYBOARD);
  adv->enableScanResponse(true);
  adv->setName(deviceName.c_str());  // phones hide unnamed devices
  updateBleAdvertising();
}

// Re-initialise BLE so a newly-set device name is advertised immediately.
// This drops any active connection (the name lives in the GAP layer).
void applyDeviceName() {
  if (ota::active()) {
    return;  // applied on the reboot that ends the update
  }
  NimBLEDevice::stopAdvertising();
  NimBLEDevice::deinit(true);
  pTx = nullptr;
  pServer = nullptr;
  pHid = nullptr;
  pHidKeyboard = nullptr;
  pHidConsumer = nullptr;
  appViaBle = false;
  appBleHandle = 0xFFFF;
  hidHostReady = false;
  capPadType = false;
  bleLinkAuthed = false;
  pendingAuthHandle = 0xFFFF;
  setupBLE();
}

// Send the same event line to the application over Bluetooth (if bonded + encrypted).
void bleSend(const String& s) {
  if (bleLinkAuthed && pTx != nullptr && pServer != nullptr &&
      pServer->getConnectedCount() > 0) {
    pTx->setValue((const uint8_t*)s.c_str(), s.length());
    pTx->notify();
  }
}

void setMode(MacroMode mode, bool persist) {
  currentMode = mode;
  digitalWrite(LED_PIN, (mode == DESKTOP_MODE) ? HIGH : LOW);
  if (persist) {
    saveSettings();
  }
}

void toggleMode() {
  setMode((currentMode == DESKTOP_MODE) ? HOME_ASSISTANT_MODE : DESKTOP_MODE, true);
  respond((currentMode == DESKTOP_MODE) ? "MODE: DESKTOP" : "MODE: HOME ASSISTANT");
}

// Start a non-blocking blink: the LED keeps blinking 80 ms on / 80 ms off while
// the main loop stays free to keep debouncing and dispatching button events.
void blinkLED(uint8_t count) {
  ledTogglesRemaining = count * 2;
  ledNextToggleAt = millis();
}

void updateLED() {
  if (ota::active()) {
    digitalWrite(LED_PIN, (millis() / 100) % 2);
    return;
  }
  if (pairingMode) {
    digitalWrite(LED_PIN, (millis() / 200) % 2);
    return;
  }
  if (ledTogglesRemaining == 0) {
    return;
  }
  unsigned long now = millis();
  if ((long)(now - ledNextToggleAt) < 0) {
    return;
  }
  bool base = (currentMode == DESKTOP_MODE);
  digitalWrite(LED_PIN, (ledTogglesRemaining % 2 == 0) ? !base : base);
  ledTogglesRemaining--;
  ledNextToggleAt = now + 80;
  if (ledTogglesRemaining == 0) {
    digitalWrite(LED_PIN, base);
  }
}

bool appSerialPresent() {
#if ARDUINO_USB_CDC_ON_BOOT
  // Native USB CDC: the cable being open is a reliable sign the app is there.
  return (bool)Serial;
#else
  return false;
#endif
}

bool appPresent() {
  if (appViaBle || appSerialPresent()) {
    return true;
  }
  return lastAppPing != 0 && (millis() - lastAppPing) < APP_PING_TIMEOUT_MS;
}

// Send a button event to the transport that actually has the app attached, so
// a LINK policy that points at an empty transport cannot swallow the press.
void forwardButtonEvent(const String& line) {
  bool toSerial = appSerialPresent();
  bool toBle = appViaBle;
  if (!toSerial && !toBle) {
    // Only a PING tells us the app exists; fall back to the link policy.
    toSerial = currentLink != LINK_BLE;
    toBle = currentLink != LINK_USB;
  } else if (toSerial && toBle && currentLink != LINK_AUTO) {
    // Both transports carry the app: the policy picks the one that executes.
    toSerial = currentLink == LINK_USB;
    toBle = currentLink == LINK_BLE;
  }
  if (toSerial) {
    Serial.println(line);
  }
  if (toBle) {
    bleSend(line);
  }
}

// ASCII -> USB HID keyboard usage (US layout). Returns false for characters
// the firmware cannot type.
bool charToHid(char c, uint8_t& mods, uint8_t& key) {
  mods = 0;
  if (c >= 'a' && c <= 'z') { key = 0x04 + (c - 'a'); return true; }
  if (c >= 'A' && c <= 'Z') { mods = 0x02; key = 0x04 + (c - 'A'); return true; }
  if (c >= '1' && c <= '9') { key = 0x1E + (c - '1'); return true; }
  if (c == '0') { key = 0x27; return true; }
  if (c == ' ') { key = 0x2C; return true; }
  if (c == '\n') { key = 0x28; return true; }
  if (c == '\t') { key = 0x2B; return true; }
  switch (c) {
    case '-': key = 0x2D; return true;
    case '=': key = 0x2E; return true;
    case '[': key = 0x2F; return true;
    case ']': key = 0x30; return true;
    case '\\': key = 0x31; return true;
    case ';': key = 0x33; return true;
    case '\'': key = 0x34; return true;
    case '`': key = 0x35; return true;
    case ',': key = 0x36; return true;
    case '.': key = 0x37; return true;
    case '/': key = 0x38; return true;
    case '!': mods = 0x02; key = 0x1E; return true;
    case '@': mods = 0x02; key = 0x1F; return true;
    case '#': mods = 0x02; key = 0x20; return true;
    case '$': mods = 0x02; key = 0x21; return true;
    case '%': mods = 0x02; key = 0x22; return true;
    case '^': mods = 0x02; key = 0x23; return true;
    case '&': mods = 0x02; key = 0x24; return true;
    case '*': mods = 0x02; key = 0x25; return true;
    case '(': mods = 0x02; key = 0x26; return true;
    case ')': mods = 0x02; key = 0x27; return true;
    case '_': mods = 0x02; key = 0x2D; return true;
    case '+': mods = 0x02; key = 0x2E; return true;
    case '{': mods = 0x02; key = 0x2F; return true;
    case '}': mods = 0x02; key = 0x30; return true;
    case '|': mods = 0x02; key = 0x31; return true;
    case ':': mods = 0x02; key = 0x33; return true;
    case '"': mods = 0x02; key = 0x34; return true;
    case '~': mods = 0x02; key = 0x35; return true;
    case '<': mods = 0x02; key = 0x36; return true;
    case '>': mods = 0x02; key = 0x37; return true;
    case '?': mods = 0x02; key = 0x38; return true;
  }
  return false;
}

void sendHidKey(uint8_t mods, uint8_t key) {
  if (pHidKeyboard == nullptr || !hidHostReady) {
    return;
  }
  uint8_t report[8] = {mods, 0, key, 0, 0, 0, 0, 0};
  pHidKeyboard->setValue(report, sizeof(report));
  pHidKeyboard->notify();
  delay(10);
  uint8_t release[8] = {0, 0, 0, 0, 0, 0, 0, 0};
  pHidKeyboard->setValue(release, sizeof(release));
  pHidKeyboard->notify();
  delay(10);
}

void sendConsumer(uint16_t usage) {
  if (pHidConsumer == nullptr || !hidHostReady) {
    return;
  }
  uint8_t report[2] = {(uint8_t)(usage & 0xFF), (uint8_t)(usage >> 8)};
  pHidConsumer->setValue(report, sizeof(report));
  pHidConsumer->notify();
  delay(20);
  uint8_t release[2] = {0, 0};
  pHidConsumer->setValue(release, sizeof(release));
  pHidConsumer->notify();
  delay(20);
}

void typeText(const char* text, uint8_t len) {
  for (uint8_t i = 0; i < len; i++) {
    uint8_t mods = 0;
    uint8_t key = 0;
    if (charToHid(text[i], mods, key)) {
      sendHidKey(mods, key);
    }
  }
}

void runLocalAction(uint8_t mode, uint8_t button, uint8_t trigger) {
  if (mode > 1 || button >= BUTTON_COUNT || trigger > 2) {
    return;
  }
  StoredAction& action = activeActions[currentHost][mode][button][trigger];
  if (action.type == SA_NONE) {
    return;
  }
  if (action.type == SA_HOST_SWITCH) {
    switchHost(action.key);
    return;
  }
  // These only make sense with the app running; warn instead of doing nothing.
  if (action.type == SA_APP_ONLY || action.type == SA_HOME_ASSISTANT ||
      !hidHostReady) {
    blinkLED(5);
    return;
  }
  switch (action.type) {
    case SA_TEXT: typeText(action.text, action.len); break;
    case SA_SHORTCUT: sendHidKey(action.mods, action.key); break;
    case SA_VOL_UP: sendConsumer(0x00E9); break;
    case SA_VOL_DOWN: sendConsumer(0x00EA); break;
    case SA_VOL_MUTE: sendConsumer(0x00E2); break;
    case SA_SCREENSHOT: sendHidKey(0x02, 0x46); break;          // Shift + PrtSc
    case SA_LOCK: sendHidKey(0x08, 0x0F); break;                // GUI + L
    case SA_TERMINAL: sendHidKey(0x01 | 0x04, 0x17); break;     // Ctrl + Alt + T
    case SA_SCREENSHOT_WIN: sendHidKey(0x02 | 0x08, 0x16); break; // Win + Shift + S
    case SA_TERMINAL_WIN:                                       // Win + X, then I
      sendHidKey(0x08, 0x1B);
      delay(300);
      sendHidKey(0, 0x0C);
      break;
    case SA_MEDIA_PLAY: sendConsumer(0x00CD); break;
    case SA_MEDIA_NEXT: sendConsumer(0x00B5); break;
    case SA_MEDIA_PREV: sendConsumer(0x00B6); break;
    default: blinkLED(5); break;
  }
}

const char* linkName() {
  return currentLink == LINK_USB ? "USB" : currentLink == LINK_BLE ? "BLE" : "AUTO";
}

void handleButtonEvent(uint8_t buttonIndex, ButtonEvent event) {
  if (!appPresent()) {
    capPadType = false;
  }
  // While pairing mode is open, a single click on B1 cancels it cleanly.
  if (pairingMode && buttonIndex == MODE_BUTTON && event == SINGLE_CLICK) {
    exitPairingMode("PAIR:CANCELLED");
    return;
  }
  // 1. Mode button (Button 1): a single click toggles the layer.
  if (buttonIndex == MODE_BUTTON && event == SINGLE_CLICK) {
    toggleMode();
  }

  // 2. Button 1 controls the pad and is not programmable: single toggles the
  //    layer, double shows the host (LED blinks once for host 1, twice for
  //    host 2), hold switches host. Nothing in the action table applies to it.
  bool switched = false;
  if (buttonIndex == MODE_BUTTON && event == HOLD) {
    switchHost(HOST_SWITCH_NEXT);
    switched = true;
  }
  if (buttonIndex == MODE_BUTTON && event == DOUBLE_CLICK) {
    blinkLED(currentHost + 1);
    return;
  }

  // 3. With the app connected, forward the event to it. Otherwise replay the
  //    action table stored in NVS over BLE HID (standalone mode). B1 single is
  //    still forwarded so the app keeps its layer in step, but never replayed.
  if (!switched) {
    if (!appPresent()) {
      if (buttonIndex != MODE_BUTTON) {
        runLocalAction(currentMode == DESKTOP_MODE ? 0 : 1, buttonIndex,
                       (uint8_t)(event - 1));
      }
    } else {
      String modeText = (currentMode == DESKTOP_MODE) ? "DESKTOP" : "HA";
      String eventText = (event == SINGLE_CLICK) ? "SINGLE" : (event == DOUBLE_CLICK) ? "DOUBLE" : "HOLD";
      uint8_t modeSlot = (currentMode == DESKTOP_MODE) ? 0 : 1;
      uint8_t type = activeActions[currentHost][modeSlot][buttonIndex][event - 1].type;
      // capability "padtype": the app asked the pad to type keyboard actions
      // itself (a locked Windows session ignores the app's synthetic input).
      // Only text and shortcuts, only while a host has the HID link up; the
      // event carries "(PAD)" so the app knows the press is already done.
      bool padTypes = capPadType && hidHostReady && buttonIndex != MODE_BUTTON &&
                      (type == SA_TEXT || type == SA_SHORTCUT);
      String line = String("[") + modeText + "] Button " + String(buttonIndex + 1) +
                    " -> " + eventText +
                    (padTypes ? " (PAD)" : " (LED Feedback Processed)");
      forwardButtonEvent(line);
      if (padTypes) {
        runLocalAction(modeSlot, buttonIndex, (uint8_t)(event - 1));
      }
    }
  }

  // 4. Global LED feedback: double = 2 blinks, hold = 3 blinks, single = none.
  if (event == DOUBLE_CLICK) {
    blinkLED(2);
  } else if (event == HOLD) {
    blinkLED(3);
  }
}

// ---------------------------------------------------------------------------
// Command protocol (USB serial + BLE RX characteristic)
//   WHO                 -> HELLO:OCTOPAD:<name>:v<version>
//   VERSION             -> VERSION:OCTOPAD:<version>
//   HELP                -> HELP:WHO,NAME,TIMING,MODE,LINK,SAVE,RESET,VERSION
//   NAME:<text>         -> NAME:OK:<text> | NAME:ERR:length
//   TIMING:<d>,<c>,<h>  -> TIMING:OK:<d>,<c>,<h> | TIMING:ERR
//   MODE:DESKTOP|HA     -> MODE: DESKTOP | MODE: HOME ASSISTANT
//   LINK:AUTO|USB|BLE   -> LINK:OK:<mode> | LINK:ERR
//   HOST:<n>|NEXT       -> HOST:OK:<n> (switch keymap; the old link is dropped)
//   ACT:<m>,<b>,<t>,<type>,<mods>,<key>,<hex>  (legacy: current host, staged)
//   ACT2:<host>,<m>,<b>,<t>,<type>,<mods>,<key>,<hex>  (staged, no reply)
//   ACTCLR[:<host>]     -> clear the staged action table of one/all hosts
//   ACTSAVE             -> ACTSAVED (commit staging to NVS)
//   PAIR                -> PAIR:ON:<n> (open 60s pairing window for active slot)
//   PAIR:CANCEL         -> PAIR:CANCELLED | PAIR:OFF
//   FORGET              -> FORGET:OK (drop every bond and host slot, stay silent)
//   PING                -> keeps the app marked present (no reply)
//   CAPS:<a>[,<b>...]   -> CAPS:OK:<granted> (switch on capabilities; "padtype")
//   SAVE                -> SAVED
//   RESET               -> RESET:OK (timings + mode + link restored, name kept)
//   INFO                -> INFO:name=...,mode=...,host=...,hosts=2,proto=2,...
//   RESTART             -> REBOOTING (reboots the ESP32)
// ---------------------------------------------------------------------------
int hexDigit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

uint16_t activeActionCount() {
  uint16_t count = 0;
  for (uint8_t mode = 0; mode < 2; mode++) {
    for (uint8_t button = 0; button < BUTTON_COUNT; button++) {
      for (uint8_t trigger = 0; trigger < 3; trigger++) {
        if (activeActions[currentHost][mode][button][trigger].type != SA_NONE) {
          count++;
        }
      }
    }
  }
  return count;
}

void processCommand(const String& l) {
  // A grant belongs to one app session. Every app identifies the pad first
  // (WHO), and an absent app cannot hold one, so a stale grant never reaches an
  // app that did not ask for it.
  if (l.startsWith("WHO") || !appPresent()) {
    capPadType = false;
  }
  if (l.startsWith("WHO")) {
    respond(helloLine());
    return;
  }
  if (l.startsWith("VERSION")) {
    respond(String("VERSION:") + DEVICE_BRAND + ":" + FIRMWARE_VERSION);
    return;
  }
  if (l.startsWith("HELP")) {
    respond("HELP:WHO,NAME,TIMING,MODE,LINK,HOST,ACT,ACT2,ACTCLR,ACTSAVE,PAIR,FORGET,PING,CAPS,SAVE,RESET,INFO,RESTART,VERSION");
    return;
  }
  if (l.startsWith("INFO")) {
    String info = String("INFO:name=") + deviceName +
                  ",mode=" + (currentMode == DESKTOP_MODE ? "DESKTOP" : "HA") +
                  ",link=" + linkName() +
                  ",host=" + String(currentHost + 1) +
                  ",hosts=" + String(HOST_SLOT_COUNT) +
                  ",proto=2" +
                  ",app=" + (appPresent() ? "1" : "0") +
                  ",hid=" + (hidHostReady ? "1" : "0") +
                  ",actions=" + activeActionCount() +
                  ",debounce=" + debounceMs + ",click=" + clickTimeoutMs +
                  ",hold=" + holdTimeoutMs + ",version=" + FIRMWARE_VERSION +
                  ",caps=padtype" +
                  ",capson=" + (capPadType ? "padtype" : "") +
                  ",pair=" + (pairingMode ? "1" : "0");
    respond(info);
    return;
  }
  if (l.startsWith("NAME:")) {
    String newName = l.substring(5);
    newName.trim();
    if (newName.length() > 0 && newName.length() <= MAX_DEVICE_NAME_LEN) {
      deviceName = newName;
      saveSettings();
      respond(String("NAME:OK:") + newName);
      applyDeviceName();
    } else {
      respond("NAME:ERR:length");
    }
    return;
  }
  if (l.startsWith("TIMING:")) {
    String rest = l.substring(7);
    int c1 = rest.indexOf(',');
    int c2 = rest.indexOf(',', c1 + 1);
    if (c1 > 0 && c2 > c1) {
      long d = strtol(rest.substring(0, c1).c_str(), nullptr, 10);
      long c = strtol(rest.substring(c1 + 1, c2).c_str(), nullptr, 10);
      long h = strtol(rest.substring(c2 + 1).c_str(), nullptr, 10);
      if (d >= 0 && d <= 200 && c >= 50 && c <= 2000 && h >= 100 && h <= 3000) {
        debounceMs = (uint16_t)d;
        clickTimeoutMs = (uint16_t)c;
        holdTimeoutMs = (uint16_t)h;
        saveSettings();
        respond(String("TIMING:OK:") + d + "," + c + "," + h);
        return;
      }
    }
    respond("TIMING:ERR");
    return;
  }
  if (l.startsWith("MODE:")) {
    String target = l.substring(5);
    target.trim();
    target.toUpperCase();
    if (target == "DESKTOP" || target == "HA" ||
        target == "HOME ASSISTANT" || target == "HOME_ASSISTANT") {
      bool wantHa = (target == "HA" || target == "HOME ASSISTANT" ||
                     target == "HOME_ASSISTANT");
      setMode(wantHa ? HOME_ASSISTANT_MODE : DESKTOP_MODE, true);
      respond(wantHa ? "MODE: HOME ASSISTANT" : "MODE: DESKTOP");
    } else {
      respond("MODE:ERR");
    }
    return;
  }
  if (l.startsWith("LINK:")) {    String target = l.substring(5);
    target.trim();
    target.toUpperCase();
    if (target == "AUTO") {
      currentLink = LINK_AUTO;
    } else if (target == "USB" || target == "WIRED") {
      currentLink = LINK_USB;
    } else if (target == "BLE" || target == "BLUETOOTH") {
      currentLink = LINK_BLE;
    } else {
      respond("LINK:ERR");
      return;
    }
    saveSettings();
    respond(String("LINK:OK:") + linkName());
    return;
  }
  if (l.startsWith("HOST:")) {
    String target = l.substring(5);
    target.trim();
    target.toUpperCase();
    if (target == "NEXT") {
      switchHost(HOST_SWITCH_NEXT);
      return;
    }
    long slot = target.toInt();
    if (slot < 1 || slot > HOST_SLOT_COUNT) {
      respond("HOST:ERR");
      return;
    }
    switchHost((uint8_t)(slot - 1));
    return;
  }
  if (l.startsWith("ACT2:")) {
    String rest = l.substring(5);
    uint8_t fields[7] = {0, 0, 0, 0, 0, 0, 0};
    int index = 0;
    bool ok = true;
    for (uint8_t i = 0; i < 7; i++) {
      int comma = rest.indexOf(',', index);
      if (comma < 0) { ok = false; break; }
      String part = rest.substring(index, comma);
      part.trim();
      long value = part.toInt();
      if (value < 0 || value > 255) { ok = false; break; }
      fields[i] = (uint8_t)value;
      index = comma + 1;
    }
    if (!ok || fields[0] >= HOST_SLOT_COUNT || fields[1] > 1 ||
        fields[2] >= BUTTON_COUNT || fields[3] > 2) {
      respond("ACT:ERR");
      return;
    }
    String hex = rest.substring(index);
    hex.trim();
    if (hex.length() % 2 != 0 || hex.length() > ACTION_TEXT_MAX * 2) {
      respond("ACT:ERR");
      return;
    }
    StoredAction& action = stagingActions[fields[0]][fields[1]][fields[2]][fields[3]];
    memset(&action, 0, sizeof(action));
    action.type = fields[4];
    action.mods = fields[5];
    action.key = fields[6];
    for (uint16_t i = 0; i + 1 < hex.length(); i += 2) {
      int hi = hexDigit(hex[i]);
      int lo = hexDigit(hex[i + 1]);
      if (hi < 0 || lo < 0) {
        respond("ACT:ERR");
        return;
      }
      action.text[action.len++] = (char)((hi << 4) | lo);
    }
    return;
  }
  if (l.startsWith("ACT:")) {
    String rest = l.substring(4);
    uint8_t fields[6] = {0, 0, 0, 0, 0, 0};
    int index = 0;
    bool ok = true;
    for (uint8_t i = 0; i < 6; i++) {
      int comma = rest.indexOf(',', index);
      if (comma < 0) { ok = false; break; }
      String part = rest.substring(index, comma);
      part.trim();
      long value = part.toInt();
      if (value < 0 || value > 255) { ok = false; break; }
      fields[i] = (uint8_t)value;
      index = comma + 1;
    }
    if (!ok || fields[0] > 1 || fields[1] >= BUTTON_COUNT || fields[2] > 2) {
      respond("ACT:ERR");
      return;
    }
    String hex = rest.substring(index);
    hex.trim();
    if (hex.length() % 2 != 0 || hex.length() > ACTION_TEXT_MAX * 2) {
      respond("ACT:ERR");
      return;
    }
    StoredAction& action = stagingActions[currentHost][fields[0]][fields[1]][fields[2]];
    memset(&action, 0, sizeof(action));
    action.type = fields[3];
    action.mods = fields[4];
    action.key = fields[5];
    for (uint16_t i = 0; i + 1 < hex.length(); i += 2) {
      int hi = hexDigit(hex[i]);
      int lo = hexDigit(hex[i + 1]);
      if (hi < 0 || lo < 0) {
        respond("ACT:ERR");
        return;
      }
      action.text[action.len++] = (char)((hi << 4) | lo);
    }
    return;
  }
  if (l.startsWith("ACTCLR")) {
    String suffix = l.substring(6);
    suffix.trim();
    if (suffix.startsWith(":")) {
      suffix = suffix.substring(1);
      suffix.trim();
    }
    if (suffix.length() == 0) {
      memset(stagingActions, 0, sizeof(stagingActions));
      return;
    }
    for (size_t i = 0; i < suffix.length(); i++) {
      if (!isDigit(suffix[i])) {
        respond("ACTCLR:ERR");
        return;
      }
    }
    long host = suffix.toInt();
    if (host < 0 || host >= HOST_SLOT_COUNT) {
      respond("ACTCLR:ERR");
      return;
    }
    memset(stagingActions[host], 0, sizeof(stagingActions[host]));
    return;
  }
  if (l.startsWith("ACTSAVE")) {
    memcpy(activeActions, stagingActions, sizeof(activeActions));
    saveActions();
    respond("ACTSAVED");
    return;
  }
  if (l.startsWith("PING")) {
    lastAppPing = millis();
    return;
  }
  if (l.startsWith("CAPS:")) {
    // Ask for capabilities by name; the reply lists the ones granted. Unknown
    // names are ignored, so a newer app can ask for more than this firmware has.
    String wanted = "," + l.substring(5) + ",";
    wanted.replace(" ", "");
    wanted.toLowerCase();
    capPadType = wanted.indexOf(",padtype,") >= 0;
    respond(String("CAPS:OK:") + (capPadType ? "padtype" : ""));
    return;
  }
  if (l.startsWith("SAVE")) {
    saveSettings();
    respond("SAVED");
    return;
  }
  if (l.startsWith("RESET")) {
    debounceMs = DEFAULT_DEBOUNCE_MS;
    clickTimeoutMs = DEFAULT_CLICK_TIMEOUT_MS;
    holdTimeoutMs = DEFAULT_HOLD_TIMEOUT_MS;
    currentLink = LINK_AUTO;
    setMode(DESKTOP_MODE, false);
    saveSettings();
    respond("RESET:OK");
    return;
  }
  if (l == "PAIR") {
    enterPairingMode(true);
    return;
  }
  if (l.startsWith("PAIR:")) {
    String target = l.substring(5);
    target.trim();
    target.toUpperCase();
    if (target == "CANCEL") {
      if (pairingMode) {
        exitPairingMode("PAIR:CANCELLED");
      } else {
        respond("PAIR:OFF");
      }
      return;
    }
    respond("PAIR:ERR");
    return;
  }
  if (l.startsWith("FORGET")) {
    forgetAllBonds();
    return;
  }
  if (l.startsWith("RESTART")) {
    respond("REBOOTING");
    delay(100);
    ESP.restart();
    return;
  }
  respond("ERR:UNKNOWN");
}

void handleCmd() {
  // Drain every complete line already in the buffer. readStringUntil() blocks
  // for a second on a partial line, which turned a USB-CDC overflow into a
  // stream of ACT:ERR replies; this reader never waits.
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n') {
      rxLine.trim();
      if (rxLine.length() > 0) {
        processCommand(rxLine);
      }
      rxLine = "";
    } else if (c != '\r') {
      if (rxLine.length() < 200) {
        rxLine += c;
      } else {
        rxLine = "";  // drop an oversized line instead of corrupting the next
      }
    }
  }
}

void setup() {
  // 50 ACT lines arrive back-to-back during a sync; the default CDC buffer is
  // far too small and silently drops bytes (causing ACT:ERR / a lost ACTSAVE).
  Serial.setRxBufferSize(4096);
  Serial.begin(115200);
  rxLine.reserve(200);
  delay(400);

  pinMode(LED_PIN, OUTPUT);

  for (uint8_t i = 0; i < BUTTON_COUNT; i++) {
    pinMode(buttonPins[i], INPUT_PULLUP);
    bool initReading = digitalRead(buttonPins[i]);

    buttons[i].pin = buttonPins[i];
    buttons[i].lastRawState = initReading;
    buttons[i].stableState = initReading;
    buttons[i].lastDebounceTime = 0;
    buttons[i].clickCount = 0;
    buttons[i].lastReleaseTime = 0;
    buttons[i].lastPressTime = 0;
    buttons[i].holdReported = false;
    buttons[i].isPressed = false;
  }

  loadSettings();
  loadActions();
  digitalWrite(LED_PIN, (currentMode == DESKTOP_MODE) ? HIGH : LOW);
  setupBLE();
  Serial.print("BLE ");
  Serial.print(deviceName);
  Serial.println(" Ready");
  Serial.println(helloLine());

  // Reset the board automatically if the main loop ever hangs.
  enableLoopWDT();
}

void loop() {
  handleCmd();
  ota::loop();
  updateLED();
  unsigned long now = millis();

  // Pairing window timeout.
  if (pairingMode && (long)(now - pairingStartedAt) >= (long)PAIRING_WINDOW_MS) {
    exitPairingMode("PAIR:TIMEOUT");
  }

  // Disconnect any non-pairing BLE peer that fails to encrypt in time.
  if (!pairingMode && pendingAuthHandle != 0xFFFF &&
      (long)(now - pendingAuthSince) >= (long)AUTH_TIMEOUT_MS) {
    uint16_t handle = pendingAuthHandle;
    pendingAuthHandle = 0xFFFF;
    if (pServer != nullptr) {
      pServer->disconnect(handle);
    }
  }

  // Pass 1: debounce and update press/release state for all buttons.
  for (uint8_t i = 0; i < BUTTON_COUNT; i++) {
    bool rawReading = digitalRead(buttons[i].pin);

    if (rawReading != buttons[i].lastRawState) {
      buttons[i].lastDebounceTime = now;
      buttons[i].lastRawState = rawReading;
    }

    if ((now - buttons[i].lastDebounceTime) >= debounceMs) {
      if (rawReading != buttons[i].stableState) {
        buttons[i].stableState = rawReading;

        if (buttons[i].stableState == LOW) {
          buttons[i].isPressed = true;
          buttons[i].lastPressTime = now;
        } else {
          buttons[i].isPressed = false;
          if (suppressRelease[i]) {
            suppressRelease[i] = false;
            buttons[i].holdReported = false;
          } else if (!buttons[i].holdReported) {
            buttons[i].clickCount++;
            buttons[i].lastReleaseTime = now;
          } else {
            buttons[i].holdReported = false;
          }
        }
      }
    }
  }

  // Chord evaluation: B1 + B2 (3s) -> pairing mode, B1 + B8 (5s) -> forget all bonds.
  bool pairHeld = buttons[MODE_BUTTON].isPressed &&
                  buttons[PAIR_CHORD_BUTTON].isPressed &&
                  !buttons[FORGET_CHORD_BUTTON].isPressed;
  bool forgetHeld = buttons[MODE_BUTTON].isPressed &&
                    buttons[FORGET_CHORD_BUTTON].isPressed &&
                    !buttons[PAIR_CHORD_BUTTON].isPressed;
  ChordState wantedChord = pairHeld ? CHORD_PAIR : (forgetHeld ? CHORD_FORGET : CHORD_NONE);
  if (wantedChord != activeChord) {
    activeChord = wantedChord;
    chordTriggered = false;
    if (activeChord != CHORD_NONE) {
      chordStartMs = now;
      uint8_t other = (activeChord == CHORD_PAIR) ? PAIR_CHORD_BUTTON : FORGET_CHORD_BUTTON;
      buttons[MODE_BUTTON].holdReported = true;
      buttons[MODE_BUTTON].clickCount = 0;
      suppressRelease[MODE_BUTTON] = true;
      buttons[other].holdReported = true;
      buttons[other].clickCount = 0;
      suppressRelease[other] = true;
    }
  } else if (activeChord == CHORD_PAIR && !chordTriggered &&
             (now - chordStartMs >= PAIRING_HOLD_MS)) {
    chordTriggered = true;
    enterPairingMode(true);
  } else if (activeChord == CHORD_FORGET && !chordTriggered &&
             (now - chordStartMs >= FORGET_HOLD_MS)) {
    chordTriggered = true;
    forgetAllBonds();
  }

  // Pass 2: normal HOLD / SINGLE / DOUBLE evaluation.
  for (uint8_t i = 0; i < BUTTON_COUNT; i++) {
    if (buttons[i].isPressed && !buttons[i].holdReported) {
      if (now - buttons[i].lastPressTime >= holdTimeoutMs) {
        buttons[i].holdReported = true;
        buttons[i].clickCount = 0;
        handleButtonEvent(i, HOLD);
      }
    }

    if (!buttons[i].isPressed) {
      if (buttons[i].clickCount == 1 && (now - buttons[i].lastReleaseTime >= clickTimeoutMs)) {
        handleButtonEvent(i, SINGLE_CLICK);
        buttons[i].clickCount = 0;
      } else if (buttons[i].clickCount >= 2) {
        handleButtonEvent(i, DOUBLE_CLICK);
        buttons[i].clickCount = 0;
      }
    }
  }

  // Keep the task watchdog happy (enabled at the end of setup()).
  feedLoopWDT();
  delay(1);
}
