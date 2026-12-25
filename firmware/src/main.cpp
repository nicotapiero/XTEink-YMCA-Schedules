// Shows the schedule BMPs in /images on the SD card.
#include <Arduino.h>
#include <BoardConfig.h>
#include <EInkDisplay.h>
#include <InputManager.h>
#include <PowerManager.h>
#include <SDCardManager.h>
#include <XteinkDetect.h>

#include "setup_text.h"
#include "update.h"

constexpr int MAX_PAGES = 40;
constexpr unsigned long IDLE_SLEEP_MS = 5UL * 60UL * 1000UL;

// The pin arguments are ignored by FreeInk (it uses the board profile).
EInkDisplay display(-1, -1, -1, -1, -1, -1);
InputManager input;

String pages[MAX_PAGES];
int pageCount = 0;

// Menu entries, matching the file name prefixes and MENU in convert.py.
const char* const CATEGORIES[] = {"pool", "group", "basketball"};
constexpr int CATEGORY_COUNT = 3;
constexpr int MENU_COUNT = CATEGORY_COUNT + 1;  // the last entry is "Update"

// Remembered through deep sleep.
RTC_DATA_ATTR bool inMenu = true;
RTC_DATA_ATTR int category = 0;
RTC_DATA_ATTR int currentPage = 0;
int turns = 0;
unsigned long lastActivity = 0;

uint32_t readLe(const uint8_t* p, int bytes) {
  uint32_t value = 0;
  for (int i = bytes - 1; i >= 0; i--) value = (value << 8) | p[i];
  return value;
}

// Loads a 1-bit, screen-sized BMP (what convert.py writes) into the framebuffer.
bool loadBmp(const String& path) {
  FsFile file = SdMan.open(path.c_str());
  if (!file) return false;

  uint8_t header[62];
  const int width = display.getDisplayWidth();
  const int height = display.getDisplayHeight();
  const int rowBytes = display.getDisplayWidthBytes();
  bool ok = file.read(header, sizeof(header)) == (int)sizeof(header) &&
            header[0] == 'B' && header[1] == 'M' &&
            (int32_t)readLe(header + 18, 4) == width &&
            (int32_t)readLe(header + 22, 4) == height &&  // bottom-up rows
            readLe(header + 28, 2) == 1 &&                // 1 bit per pixel
            readLe(header + 30, 4) == 0 &&                // uncompressed
            file.seekSet(readLe(header + 10, 4));

  const int stride = ((width + 31) / 32) * 4;  // BMP rows are padded to 4 bytes
  uint8_t row[128];
  uint8_t* fb = display.getFrameBuffer();
  for (int y = height - 1; ok && y >= 0; y--) {
    ok = file.read(row, stride) == stride;
    if (ok) memcpy(fb + y * rowBytes, row, rowBytes);
  }
  file.close();
  return ok;
}

// Thick bars show a problem even without the serial monitor:
// 1 = no SD card, 2 = no manifest, 3 = bad or missing image.
void showError(int code, const char* message) {
  Serial.println(message);
  display.clearScreen(0xFF);
  uint8_t* fb = display.getFrameBuffer();
  const int rowBytes = display.getDisplayWidthBytes();
  for (int i = 0; i < code; i++)
    memset(fb + (100 + i * 80) * rowBytes, 0x00, 40 * rowBytes);
  display.displayBuffer(EInkDisplay::FULL_REFRESH);
}

void showImage(const String& name, bool full) {
  const String path = "/images/" + name;
  Serial.println(path);
  if (!loadBmp(path)) {
    showError(3, "Could not load image");
    return;
  }
  // A full refresh now and then clears e-ink ghosting.
  if (++turns >= 6) full = true;
  if (full) turns = 0;
  display.displayBuffer(full ? EInkDisplay::FULL_REFRESH : EInkDisplay::FAST_REFRESH);
}

// Moves to the next or previous page of the chosen schedule, wrapping around.
// A step of 0 stays put if the current page belongs to it, else finds its first.
bool selectPage(int step) {
  if (!pageCount) return false;
  if (currentPage < 0 || currentPage >= pageCount) currentPage = 0;
  if (step == 0) {
    if (pages[currentPage].startsWith(CATEGORIES[category])) return true;
    currentPage = pageCount - 1;
    step = 1;
  }
  for (int tries = 0; tries < pageCount; tries++) {
    currentPage = (currentPage + step + pageCount) % pageCount;
    if (pages[currentPage].startsWith(CATEGORIES[category])) return true;
  }
  return false;
}

void show(bool full) {
  if (!inMenu && category < CATEGORY_COUNT && selectPage(0)) {
    showImage(pages[currentPage], full);
  } else {
    inMenu = true;
    showImage("menu_" + String(category) + ".bmp", full);
  }
}

bool haveImages() { return SdMan.exists("/images/menu_0.bmp"); }

void readManifest() {
  const String text = SdMan.readFile("/images/manifest.txt");
  int start = 0;
  while (start < (int)text.length() && pageCount < MAX_PAGES) {
    int end = text.indexOf('\n', start);
    if (end < 0) end = text.length();
    String name = text.substring(start, end);
    name.trim();
    if (name.length()) pages[pageCount++] = name;
    start = end + 1;
  }
}

void runUpdate() {
  showImage("updating.bmp", false);
  const bool ok = updateImages();
  pageCount = 0;
  readManifest();
  currentPage = 0;
  if (ok) {
    show(true);
  } else {
    showImage("failed.bmp", true);
    delay(3000);
    show(true);
  }
  lastActivity = millis();
}

void showText(const uint8_t* text) {
  display.clearScreen(0xFF);
  display.drawImage(text, (display.getDisplayWidth() - TEXT_WIDTH) / 2,
                    (display.getDisplayHeight() - TEXT_HEIGHT) / 2, TEXT_WIDTH, TEXT_HEIGHT, true);
  display.displayBuffer(EInkDisplay::FULL_REFRESH);
}

// First run: the card has no images yet, so fetch them all.
void firstSetup() {
  showText(SETUP_TEXT);
  if (updateImages()) {
    pageCount = 0;
    readManifest();
    currentPage = 0;
    category = 0;
    inMenu = true;
    show(true);
  } else {
    showText(SETUP_FAILED_TEXT);
  }
  lastActivity = millis();
}

// A white "Z" in a black square, drawn over the current screen.
void drawSleepBadge() {
  uint8_t* fb = display.getFrameBuffer();
  const int rowBytes = display.getDisplayWidthBytes();
  const int size = 28, inset = 12;  // inset keeps it clear of the bezel
  const int left = display.getDisplayWidth() - inset - size;
  const int top = inset;

  for (int y = 0; y < size; y++) {
    for (int x = 0; x < size; x++) {
      const bool inside = x >= 7 && x <= 20 && y >= 6 && y <= 21;
      const bool bar = y <= 8 || y >= 19;
      const bool diagonal = abs((x - 7) - (21 - y) * 13 / 15) <= 2;

      uint8_t& pixels = fb[(top + y) * rowBytes + (left + x) / 8];
      const uint8_t bit = 0x80 >> ((left + x) % 8);
      if (inside && (bar || diagonal)) pixels |= bit;
      else pixels &= ~bit;
    }
  }
}

void goToSleep() {
  drawSleepBadge();
  display.displayBuffer(EInkDisplay::FAST_REFRESH);
  display.deepSleep();  // the picture stays on screen
  freeink::PowerManager::powerDownRailsForSleep();
  freeink::PowerManager::deepSleepUntilPowerButton();
}

void setup() {
  Serial.begin(115200);

  const bool isX3 = freeink::selectXteinkDevice();
  if (isX3) display.setDisplayX3();
  const bool haveCard = SdMan.begin();  // before the display: they share SPI
  display.begin();

  // Don't treat the press that woke us as a request to sleep again.
  freeink::PowerManager::waitForPowerButtonRelease();
  input.begin();
  lastActivity = millis();

  if (!haveCard) {
    showError(1, "No SD card");
    return;
  }
  readManifest();
  if (haveImages()) {
    show(true);
  } else {
    firstSetup();
  }
}

void loop() {
  input.update();
  if (input.wasAnyPressed() || input.wasAnyReleased()) lastActivity = millis();

  if (input.wasReleased(InputManager::BTN_POWER) || millis() - lastActivity > IDLE_SLEEP_MS)
    goToSleep();

  // Swap the 1 and -1 to reverse the direction of the arrow buttons.
  int step = 0;
  if (input.wasPressed(InputManager::BTN_RIGHT) || input.wasPressed(InputManager::BTN_DOWN)) step = -1;
  if (input.wasPressed(InputManager::BTN_LEFT) || input.wasPressed(InputManager::BTN_UP)) step = 1;

  if (!haveImages()) {
    if (input.wasPressed(InputManager::BTN_CONFIRM)) firstSetup();
  } else {
    if (inMenu) {
      if (step) {
        category = (category + step + MENU_COUNT) % MENU_COUNT;
        show(false);
      } else if (input.wasPressed(InputManager::BTN_CONFIRM)) {
        if (category == CATEGORY_COUNT) {
          runUpdate();
        } else {
          inMenu = false;
          show(true);
        }
      }
    } else if (input.wasPressed(InputManager::BTN_BACK)) {
      inMenu = true;
      show(true);
    } else if (step && selectPage(step)) {
      showImage(pages[currentPage], false);
    }
  }
  delay(20);
}