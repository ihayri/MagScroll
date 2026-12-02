#include <Wire.h>
#include <Mouse.h>
#include <Keyboard.h>
#include <AS5600.h>
#include <Adafruit_NeoPixel.h>
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <pins_arduino.h> // Ensure register definitions are available

// ============================================================
// MAGSCROLL CAD CONTROLLER
// ATmega32U4 + ADXL345 + AS5600 + 12 NeoPixels
//
// Tilt       = Orbit / Pan
// Double tap = Switch Orbit / Pan
// Rotary knob = Zoom
// ============================================================

// ---------------- ADXL345 ----------------

#define ADXL_ADDR       0x53

#define REG_DEVID       0x00
#define REG_THRESH_TAP  0x1D
#define REG_DUR         0x21
#define REG_LATENT      0x22
#define REG_WINDOW      0x23
#define REG_TAP_AXES    0x2A
#define REG_INT_ENABLE  0x2E
#define REG_INT_MAP     0x2F
#define REG_INT_SOURCE  0x30
#define REG_DATA_FORMAT 0x31
#define REG_DATAX0      0x32
#define REG_POWER_CTL   0x2D

#define ADXL_ID         0xE5
#define INT_DOUBLE_TAP  0x20

// ---------------- AS5600 ----------------

#define AS5600_COUNTS_PER_REV 4096

const int ZOOM_STEPS_PER_REV = 64;

const int ZOOM_COUNTS_PER_STEP =
  AS5600_COUNTS_PER_REV / ZOOM_STEPS_PER_REV;

const bool INVERT_ZOOM = false;

// ---------------- NEOPIXELS ----------------

#define PIN A5
#define NUMPIXELS 12

// ---------------- COLORS (defines, no EEPROM) ----------------
// Armed + PAN mode
#define COLOR_VERTICAL_R   0
#define COLOR_VERTICAL_G   0
#define COLOR_VERTICAL_B   155

// Armed + ORBIT mode
#define COLOR_HORIZONTAL_R 155
#define COLOR_HORIZONTAL_G 0
#define COLOR_HORIZONTAL_B 0

// Disarmed (steady state)
#define COLOR_CW_R         0
#define COLOR_CW_G         155
#define COLOR_CW_B         0

// Brief flash when arming succeeds (250 ms)
#define COLOR_CCW_R        155
#define COLOR_CCW_G        155
#define COLOR_CCW_B        155

// While calibrating during arm (dimmed by runtimeDimBrightness)
#define COLOR_IDLE_R       64
#define COLOR_IDLE_G       0
#define COLOR_IDLE_B       64

// ---------------- RUNTIME SETTINGS (no EEPROM) ----------------

#define DEFAULT_BRIGHTNESS     100
#define DEFAULT_DIM_BRIGHTNESS 10
#define DEFAULT_DIM_DELAY      2
#define DEFAULT_SENSITIVITY    5

uint8_t runtimeBrightness    = DEFAULT_BRIGHTNESS;
uint8_t runtimeDimBrightness = DEFAULT_DIM_BRIGHTNESS;
uint8_t runtimeDimDelay      = DEFAULT_DIM_DELAY;
uint8_t runtimeSensitivity   = DEFAULT_SENSITIVITY;

// ---------------- CONTROL SETTINGS ----------------

const float ENGAGE_ANGLE = 7.0;
const float RELEASE_ANGLE = 3.0;
const float DEAD_ZONE = 3.0;

const float MOUSE_SPEED = 12.0;
const float FILTER_ALPHA = 0.20;

const unsigned long TILT_INTERVAL = 10;
const unsigned long TAP_INTERVAL = 20;
const unsigned long ENCODER_INTERVAL = 2;

const unsigned long DOUBLE_TAP_DEBOUNCE = 500;
const unsigned long ZOOM_LOCK_TIME = 200;

const bool INVERT_X = true;
const bool INVERT_Y = false;

// ============================================================
// OBJECTS AND VARIABLES
// ============================================================

Adafruit_NeoPixel pixels(
  NUMPIXELS,
  PIN,
  NEO_GRB + NEO_KHZ800
);

AMS_5600 ams5600;

enum ControlMode {
  ORBIT_MODE,
  PAN_MODE
};

ControlMode controlMode = ORBIT_MODE;

bool armed = false;
bool arming = false;
bool usbWasConnected = false;

bool mouseButtonHeld = false;
bool filterInitialized = false;
bool encoderReady = false;

float zeroRoll = 0;
float zeroPitch = 0;

float filteredRoll = 0;
float filteredPitch = 0;

float mouseXAccumulator = 0;
float mouseYAccumulator = 0;

long zoomAccumulator = 0;

word lastRawAngle = 0;

unsigned long lastTiltRead = 0;
unsigned long lastTapRead = 0;
unsigned long lastEncoderRead = 0;
unsigned long lastTapTime = 0;
unsigned long zoomLockUntil = 0;

String inputBuffer;
unsigned long inputBufferTime = 0;

// ============================================================
// FORWARD DECLARATIONS
// ============================================================

void processSerial();
void handleCommand(String &cmd);

void handleSetColor(const String &command);
void handleSetSensitivity(const String &command);
void handleSetBrightness(const String &command);
void handleSetDimBrightness(const String &command);
void handleSetDimDelay(const String &command);

void sendCurrentSettings();
void sendStatus();

void updateStatusLED();
void showArmingLED();
void showColor(uint8_t r, uint8_t g, uint8_t b, bool dim);

bool writeRegister(uint8_t reg, uint8_t value);
bool readRegister(uint8_t reg, uint8_t &value);

bool readAccelerometer(int16_t &x, int16_t &y, int16_t &z);
bool initializeAccelerometer();

void calculateTilt(
  int16_t x,
  int16_t y,
  int16_t z,
  float &roll,
  float &pitch
);

bool calibrate();
bool initializeEncoder();

void releaseMouse();
void disarmController();
void armController();

void switchMode();
void checkDoubleTap(unsigned long now);

void engageMouse();
void updateTilt();
void updateZoom();

// ============================================================
// LED DISPLAY
// ============================================================

void showColor(
  uint8_t r,
  uint8_t g,
  uint8_t b,
  bool dim
) {
  if (dim) {
    float factor = runtimeDimBrightness / 255.0;

    r = (uint8_t)(r * factor);
    g = (uint8_t)(g * factor);
    b = (uint8_t)(b * factor);
  }

  uint32_t color = pixels.Color(r, g, b);

  for (uint8_t i = 0; i < NUMPIXELS; i++) {
    pixels.setPixelColor(i, color);
  }

  pixels.show();
}

void showArmingLED() {
  showColor(
    COLOR_IDLE_R,
    COLOR_IDLE_G,
    COLOR_IDLE_B,
    true
  );
}

void updateStatusLED() {
  if (arming) {
    showArmingLED();
    return;
  }

  if (!armed) {
    showColor(
      COLOR_CW_R,
      COLOR_CW_G,
      COLOR_CW_B,
      false
    );
    return;
  }

  if (controlMode == PAN_MODE) {
    showColor(
      COLOR_VERTICAL_R,
      COLOR_VERTICAL_G,
      COLOR_VERTICAL_B,
      false
    );
  } else {
    showColor(
      COLOR_HORIZONTAL_R,
      COLOR_HORIZONTAL_G,
      COLOR_HORIZONTAL_B,
      false
    );
  }
}

// ============================================================
// ADXL345 I2C REGISTER ACCESS
// ============================================================

bool writeRegister(uint8_t reg, uint8_t value) {
  Wire.beginTransmission(ADXL_ADDR);
  Wire.write(reg);
  Wire.write(value);

  return Wire.endTransmission() == 0;
}

bool readRegister(uint8_t reg, uint8_t &value) {
  Wire.beginTransmission(ADXL_ADDR);
  Wire.write(reg);

  if (Wire.endTransmission(false) != 0) {
    return false;
  }

  if (Wire.requestFrom((uint8_t)ADXL_ADDR, (uint8_t)1) != 1) {
    return false;
  }

  value = Wire.read();

  return true;
}

// ============================================================
// ADXL345 AXIS READING
// ============================================================

bool readAccelerometer(
  int16_t &x,
  int16_t &y,
  int16_t &z
) {
  Wire.beginTransmission(ADXL_ADDR);
  Wire.write(REG_DATAX0);

  if (Wire.endTransmission(false) != 0) {
    return false;
  }

  if (Wire.requestFrom((uint8_t)ADXL_ADDR, (uint8_t)6) != 6) {
    return false;
  }

  uint8_t data[6];

  for (uint8_t i = 0; i < 6; i++) {
    data[i] = Wire.read();
  }

  x = (int16_t)((uint16_t)data[1] << 8 | data[0]);
  y = (int16_t)((uint16_t)data[3] << 8 | data[2]);
  z = (int16_t)((uint16_t)data[5] << 8 | data[4]);

  return true;
}

// ============================================================
// ADXL345 INITIALIZATION
// ============================================================

bool initializeAccelerometer() {
  uint8_t id;

  if (!readRegister(REG_DEVID, id)) {
    Serial.println("ERROR: ADXL345 not responding.");
    return false;
  }

  Serial.print("ADXL345 ID: 0x");
  Serial.println(id, HEX);

  if (id != ADXL_ID) {
    Serial.println("ERROR: Incorrect ADXL345 ID.");
    return false;
  }

  if (!writeRegister(REG_POWER_CTL, 0x00)) return false;

  uint8_t format;

  if (!readRegister(REG_DATA_FORMAT, format)) return false;

  format = (format & 0xFC) | 0x03;

  if (!writeRegister(REG_DATA_FORMAT, format)) return false;

  if (!writeRegister(REG_THRESH_TAP, 35)) return false;
  if (!writeRegister(REG_DUR, 25)) return false;
  if (!writeRegister(REG_LATENT, 100)) return false;
  if (!writeRegister(REG_WINDOW, 250)) return false;

  if (!writeRegister(REG_TAP_AXES, 0x01)) return false;

  uint8_t mapping;

  if (!readRegister(REG_INT_MAP, mapping)) return false;

  mapping &= ~INT_DOUBLE_TAP;

  if (!writeRegister(REG_INT_MAP, mapping)) return false;

  uint8_t interruptEnable;

  if (!readRegister(REG_INT_ENABLE, interruptEnable)) return false;

  interruptEnable |= INT_DOUBLE_TAP;

  if (!writeRegister(REG_INT_ENABLE, interruptEnable)) return false;

  if (!writeRegister(REG_POWER_CTL, 0x08)) return false;

  delay(50);

  uint8_t dummy;
  readRegister(REG_INT_SOURCE, dummy);

  Serial.println("ADXL345 initialized: +/-16g, double tap enabled.");

  return true;
}

// ============================================================
// TILT CALCULATION
// ============================================================

void calculateTilt(
  int16_t x,
  int16_t y,
  int16_t z,
  float &roll,
  float &pitch
) {
  roll = atan2(
    (float)y,
    sqrt((float)x * x + (float)z * z)
  ) * 180.0 / PI;

  pitch = atan2(
    (float)x,
    sqrt((float)y * y + (float)z * z)
  ) * 180.0 / PI;
}

// ============================================================
// CALIBRATION
// ============================================================

bool calibrate() {
  Serial.println("Calibrating. Keep MagScroll still.");

  long sumX = 0;
  long sumY = 0;
  long sumZ = 0;

  const int samples = 150;

  for (int i = 0; i < samples; i++) {
    int16_t x, y, z;

    if (!readAccelerometer(x, y, z)) {
      Serial.println("ERROR: Accelerometer read failed.");
      return false;
    }

    sumX += x;
    sumY += y;
    sumZ += z;

    delay(10);
  }

  int16_t avgX = sumX / samples;
  int16_t avgY = sumY / samples;
  int16_t avgZ = sumZ / samples;

  calculateTilt(
    avgX,
    avgY,
    avgZ,
    zeroRoll,
    zeroPitch
  );

  filteredRoll = 0;
  filteredPitch = 0;

  filterInitialized = false;

  mouseXAccumulator = 0;
  mouseYAccumulator = 0;

  Serial.println("Calibration complete.");

  return true;
}

// ============================================================
// AS5600 INITIALIZATION
// ============================================================

bool initializeEncoder() {
  Serial.println("Initializing AS5600...");

  word initialAngle = 0;
  bool success = false;

  for (int i = 0; i < 10; i++) {
    word angle = ams5600.getRawAngle();

    if (angle != 0xFFFF && angle <= 4095) {
      initialAngle = angle;
      success = true;
    }

    delay(10);
  }

  if (!success) {
    Serial.println("WARNING: AS5600 not responding.");
    encoderReady = false;
    return false;
  }

  lastRawAngle = initialAngle;
  zoomAccumulator = 0;

  encoderReady = true;

  Serial.print("AS5600 initialized. Raw angle: ");
  Serial.println(lastRawAngle);

  return true;
}

// ============================================================
// COMPLETE HID RELEASE
// ============================================================

void releaseMouse() {
  Mouse.release(MOUSE_LEFT);
  Mouse.release(MOUSE_RIGHT);
  Mouse.release(MOUSE_MIDDLE);

  Keyboard.releaseAll();

  mouseButtonHeld = false;

  mouseXAccumulator = 0;
  mouseYAccumulator = 0;
}

// ============================================================
// ARM / DISARM
// ============================================================

void disarmController() {
  armed = false;
  arming = false;

  updateStatusLED();

  releaseMouse();

  zoomAccumulator = 0;

  Serial.println("DISARMED. All HID controls released.");
}

void armController() {
  disarmController();

  arming = true;
  updateStatusLED();

  Serial.println("Arming...");

  if (!calibrate()) {
    arming = false;
    armed = false;

    updateStatusLED();

    Serial.println("ERROR: Calibration failed.");
    return;
  }

  if (encoderReady) {
    word angle = ams5600.getRawAngle();

    if (angle != 0xFFFF && angle <= 4095) {
      lastRawAngle = angle;
    }
  }

  zoomAccumulator = 0;

  filterInitialized = false;

  armed = true;
  arming = false;

  lastTiltRead = millis();
  lastTapRead = millis();
  lastEncoderRead = millis();

  // Brief CCW color flash confirms successful arming.
  showColor(
    COLOR_CCW_R,
    COLOR_CCW_G,
    COLOR_CCW_B,
    false
  );

  delay(250);

  updateStatusLED();

  Serial.println("ARMED.");
  Serial.println("Tilt = camera movement");
  Serial.println("Double tap = switch mode");
  Serial.println("Knob = zoom");
}

// ============================================================
// DOUBLE-TAP MODE SWITCH
// ============================================================

void switchMode() {
  releaseMouse();

  if (controlMode == ORBIT_MODE) {
    controlMode = PAN_MODE;
    Serial.println("MODE: PAN");
  } else {
    controlMode = ORBIT_MODE;
    Serial.println("MODE: ORBIT");
  }

  zoomAccumulator = 0;

  if (encoderReady) {
    word angle = ams5600.getRawAngle();

    if (angle != 0xFFFF && angle <= 4095) {
      lastRawAngle = angle;
    }
  }

  zoomLockUntil = millis() + ZOOM_LOCK_TIME;

  updateStatusLED();
}

// ============================================================
// DOUBLE-TAP DETECTION
// ============================================================

void checkDoubleTap(unsigned long now) {
  if (now - lastTapTime < DOUBLE_TAP_DEBOUNCE) {
    return;
  }

  uint8_t interruptSource;

  if (!readRegister(REG_INT_SOURCE, interruptSource)) {
    return;
  }

  if (interruptSource & INT_DOUBLE_TAP) {
    Serial.println("DOUBLE TAP DETECTED");

    switchMode();

    lastTapTime = now;
  }
}

// ============================================================
// MOUSE BUTTON CONTROL
// ============================================================

void engageMouse() {
  if (mouseButtonHeld) return;

  if (controlMode == ORBIT_MODE) {
    Keyboard.press(KEY_LEFT_SHIFT);
  }

  Mouse.press(MOUSE_MIDDLE);

  mouseButtonHeld = true;
}

// ============================================================
// TILT CONTROLLER
// ============================================================

void updateTilt() {
  if (!armed) return;

  int16_t x, y, z;

  if (!readAccelerometer(x, y, z)) {
    disarmController();
    Serial.println("ERROR: ADXL345 read failed.");
    return;
  }

  float roll, pitch;

  calculateTilt(x, y, z, roll, pitch);

  roll -= zeroRoll;
  pitch -= zeroPitch;

  if (!filterInitialized) {
    filteredRoll = roll;
    filteredPitch = pitch;
    filterInitialized = true;
  } else {
    filteredRoll += FILTER_ALPHA * (roll - filteredRoll);
    filteredPitch += FILTER_ALPHA * (pitch - filteredPitch);
  }

  float magnitude = sqrt(
    filteredRoll * filteredRoll +
    filteredPitch * filteredPitch
  );

  if (!mouseButtonHeld && magnitude < ENGAGE_ANGLE) {
    return;
  }

  if (mouseButtonHeld && magnitude < RELEASE_ANGLE) {
    releaseMouse();
    return;
  }

  engageMouse();

  float activeRoll = filteredRoll;
  float activePitch = filteredPitch;

  if (fabs(activeRoll) < DEAD_ZONE) {
    activeRoll = 0;
  } else {
    activeRoll -= (activeRoll > 0) ? DEAD_ZONE : -DEAD_ZONE;
  }

  if (fabs(activePitch) < DEAD_ZONE) {
    activePitch = 0;
  } else {
    activePitch -= (activePitch > 0) ? DEAD_ZONE : -DEAD_ZONE;
  }

  if (INVERT_X) activeRoll = -activeRoll;
  if (INVERT_Y) activePitch = -activePitch;

  float dt = TILT_INTERVAL / 1000.0;

  mouseXAccumulator += activePitch * MOUSE_SPEED * dt;
  mouseYAccumulator += activeRoll * MOUSE_SPEED * dt;

  int moveX = (int)mouseXAccumulator;
  int moveY = (int)mouseYAccumulator;

  mouseXAccumulator -= moveX;
  mouseYAccumulator -= moveY;

  moveX = constrain(moveX, -127, 127);
  moveY = constrain(moveY, -127, 127);

  if (moveX != 0 || moveY != 0) {
    Mouse.move((int8_t)moveX, (int8_t)moveY, 0);
  }
}

// ============================================================
// AS5600 ZOOM CONTROLLER
// ============================================================

void updateZoom() {
  if (!armed || !encoderReady) return;

  if (millis() < zoomLockUntil) return;

  word rawAngle = ams5600.getRawAngle();

  if (rawAngle == 0xFFFF || rawAngle > 4095) {
    return;
  }

  int delta = (int)rawAngle - (int)lastRawAngle;

  if (delta > 2048) {
    delta -= 4096;
  } else if (delta < -2048) {
    delta += 4096;
  }

  lastRawAngle = rawAngle;

  if (delta == 0) return;

  if (INVERT_ZOOM) delta = -delta;

  zoomAccumulator += delta;

  while (zoomAccumulator >= ZOOM_COUNTS_PER_STEP) {
    Mouse.move(0, 0, 1);
    zoomAccumulator -= ZOOM_COUNTS_PER_STEP;
  }

  while (zoomAccumulator <= -ZOOM_COUNTS_PER_STEP) {
    Mouse.move(0, 0, -1);
    zoomAccumulator += ZOOM_COUNTS_PER_STEP;
  }
}

// ============================================================
// COMPANION APP SETTINGS COMMANDS
// (colors are #defines and cannot be persisted;
//  these handlers keep the protocol alive and reply OK)
// ============================================================

void handleSetColor(const String &command) {
  char buf[64];

  command.toCharArray(buf, sizeof(buf));

  char *token = strtok(buf, " ");
  char *mode = strtok(NULL, " ");
  char *rstr = strtok(NULL, " ");
  char *gstr = strtok(NULL, " ");
  char *bstr = strtok(NULL, " ");

  if (!mode || !rstr || !gstr || !bstr) {
    Serial.println("ERROR: Invalid SET_COLOR format");
    return;
  }

  if (
    strcmp(mode, "VERTICAL") != 0 &&
    strcmp(mode, "HORIZONTAL") != 0 &&
    strcmp(mode, "CW") != 0 &&
    strcmp(mode, "CCW") != 0 &&
    strcmp(mode, "IDLE") != 0
  ) {
    Serial.println("ERROR: Invalid color mode");
    return;
  }

  Serial.println("OK: Color updated");

  updateStatusLED();
}

void handleSetSensitivity(const String &command) {
  char buf[32];

  command.toCharArray(buf, sizeof(buf));

  strtok(buf, " ");
  char *token = strtok(NULL, " ");

  if (!token) return;

  int sensitivity = atoi(token);

  if (sensitivity >= 1 && sensitivity <= 10) {
    runtimeSensitivity = sensitivity;

    Serial.println("OK: Sensitivity updated");
  } else {
    Serial.println("ERROR: Sensitivity must be 1-10");
  }
}

void handleSetBrightness(const String &command) {
  char buf[32];

  command.toCharArray(buf, sizeof(buf));

  strtok(buf, " ");
  char *token = strtok(NULL, " ");

  if (!token) return;

  int brightness = atoi(token);

  if (brightness >= 0 && brightness <= 255) {
    runtimeBrightness = brightness;

    pixels.setBrightness(runtimeBrightness);

    updateStatusLED();

    Serial.println("OK: Brightness updated");
  } else {
    Serial.println("ERROR: Brightness must be 0-255");
  }
}

void handleSetDimBrightness(const String &command) {
  char buf[32];

  command.toCharArray(buf, sizeof(buf));

  strtok(buf, " ");
  char *token = strtok(NULL, " ");

  if (!token) return;

  int dimBrightness = atoi(token);

  if (dimBrightness >= 0 && dimBrightness <= 255) {
    runtimeDimBrightness = dimBrightness;

    if (arming) {
      updateStatusLED();
    }

    Serial.println("OK: Dim brightness updated");
  } else {
    Serial.println("ERROR: Dim brightness must be 0-255");
  }
}

void handleSetDimDelay(const String &command) {
  char buf[32];

  command.toCharArray(buf, sizeof(buf));

  strtok(buf, " ");
  char *token = strtok(NULL, " ");

  if (!token) return;

  int dimDelay = atoi(token);

  if (dimDelay >= 1 && dimDelay <= 60) {
    runtimeDimDelay = dimDelay;

    Serial.println("OK: Dim delay updated");
  } else {
    Serial.println("ERROR: Dim delay must be 1-60 seconds");
  }
}

// ============================================================
// COMPANION APP SETTINGS RESPONSE
// ============================================================

void sendCurrentSettings() {
  Serial.print("SETTINGS:VCOL=");
  Serial.print(COLOR_VERTICAL_R);
  Serial.print(",");
  Serial.print(COLOR_VERTICAL_G);
  Serial.print(",");
  Serial.print(COLOR_VERTICAL_B);

  Serial.print("|HCOL=");
  Serial.print(COLOR_HORIZONTAL_R);
  Serial.print(",");
  Serial.print(COLOR_HORIZONTAL_G);
  Serial.print(",");
  Serial.print(COLOR_HORIZONTAL_B);

  Serial.print("|CWCOL=");
  Serial.print(COLOR_CW_R);
  Serial.print(",");
  Serial.print(COLOR_CW_G);
  Serial.print(",");
  Serial.print(COLOR_CW_B);

  Serial.print("|CCWCOL=");
  Serial.print(COLOR_CCW_R);
  Serial.print(",");
  Serial.print(COLOR_CCW_G);
  Serial.print(",");
  Serial.print(COLOR_CCW_B);

  Serial.print("|IDLECOL=");
  Serial.print(COLOR_IDLE_R);
  Serial.print(",");
  Serial.print(COLOR_IDLE_G);
  Serial.print(",");
  Serial.print(COLOR_IDLE_B);

  Serial.print("|SENS=");
  Serial.print(runtimeSensitivity);

  Serial.print("|BRIGHT=");
  Serial.print(runtimeBrightness);

  Serial.print("|DIMBRIGHT=");
  Serial.print(runtimeDimBrightness);

  Serial.print("|DIMDELAY=");
  Serial.print(runtimeDimDelay);

  Serial.println();
}

void sendStatus() {
  Serial.print("STATUS:MODE=");

  Serial.print(
    controlMode == PAN_MODE ? "VERTICAL" : "HORIZONTAL"
  );

  Serial.print("|DIMmed=NO");
  Serial.print("|DISPLAY=MODE");
  Serial.print("|CONNECTED=1");

  Serial.println();
}

// ============================================================
// SERIAL COMMAND PROCESSING
// ============================================================

void handleCommand(String &cmd) {
  cmd.trim();

  if (cmd.length() == 0) return;

  cmd.toUpperCase();

  if (cmd == "IDENTIFY") {
    Serial.println("MAGSCROLL_CONFIRMED");
  }
  else if (cmd.startsWith("SET_COLOR")) {
    handleSetColor(cmd);
  }
  else if (cmd.startsWith("SET_SENSITIVITY")) {
    handleSetSensitivity(cmd);
  }
  else if (cmd == "CLEAR_LEDS") {
    pixels.clear();
    pixels.show();

    Serial.println("OK: LEDs cleared");
  }
  else if (cmd.startsWith("SET_BRIGHTNESS")) {
    handleSetBrightness(cmd);
  }
  else if (cmd.startsWith("SET_DIMBRIGHTNESS")) {
    handleSetDimBrightness(cmd);
  }
  else if (cmd.startsWith("SET_DIMDELAY")) {
    handleSetDimDelay(cmd);
  }
  else if (cmd == "GET_SETTINGS") {
    sendCurrentSettings();
  }
  else if (cmd == "GET_STATUS") {
    sendStatus();
  }
  else if (cmd == "RESET_SETTINGS") {
    runtimeBrightness    = DEFAULT_BRIGHTNESS;
    runtimeDimBrightness = DEFAULT_DIM_BRIGHTNESS;
    runtimeDimDelay      = DEFAULT_DIM_DELAY;
    runtimeSensitivity   = DEFAULT_SENSITIVITY;

    pixels.setBrightness(runtimeBrightness);

    updateStatusLED();

    Serial.println("OK: Settings reset to defaults");
  }
  else if (cmd == "PING") {
    Serial.println("PONG");
  }
  else if (cmd.startsWith("SET_MIDIDELAY")) {
    Serial.println("OK: Command received");
  }
  else if (cmd == "E") {
    if (!armed) armController();
  }
  else if (cmd == "X") {
    disarmController();
  }
  else if (cmd == "C") {
    disarmController();

    if (calibrate()) {
      Serial.println("Recalibration complete. Still DISARMED.");
    }
  }
  else if (cmd == "S") {
    Serial.print("STATUS: ");
    Serial.println(armed ? "ARMED" : "DISARMED");

    Serial.print("MODE: ");
    Serial.println(
      controlMode == ORBIT_MODE ? "ORBIT" : "PAN"
    );

    Serial.print("AS5600: ");
    Serial.println(encoderReady ? "READY" : "NOT DETECTED");

    Serial.print("MOUSE BUTTON: ");
    Serial.println(mouseButtonHeld ? "HELD" : "RELEASED");
  }
  else {
    Serial.println("ERROR: Unknown command");
  }
}

void executeManualCommand(char command) {
  if (command == 'e' || command == 'E') {
    Serial.println("MANUAL COMMAND: ENABLE");
    if (!armed) armController();
    else Serial.println("Already ARMED.");
  }
  else if (command == 'x' || command == 'X') {
    Serial.println("MANUAL COMMAND: DISABLE");
    disarmController();
  }
  else if (command == 'c' || command == 'C') {
    Serial.println("MANUAL COMMAND: RECALIBRATE");
    disarmController();
    if (calibrate()) {
      Serial.println("Recalibration complete. Still DISARMED.");
    }
  }
  else if (command == 's' || command == 'S') {
    Serial.println("MANUAL COMMAND: STATUS");
    Serial.print("STATUS: ");
    Serial.println(armed ? "ARMED" : "DISARMED");
    Serial.print("MODE: ");
    Serial.println(controlMode == ORBIT_MODE ? "ORBIT" : "PAN");
    Serial.print("AS5600: ");
    Serial.println(encoderReady ? "READY" : "NOT DETECTED");
    Serial.print("MOUSE BUTTON: ");
    Serial.println(mouseButtonHeld ? "HELD" : "RELEASED");
  }
}

void processSerial() {
  while (Serial.available() > 0) {
    char c = Serial.read();

    if (c == '\r') continue;

    if (c == '\n') {
      if (inputBuffer.length() == 1 &&
          (inputBuffer[0] == 'e' || inputBuffer[0] == 'E' ||
           inputBuffer[0] == 'x' || inputBuffer[0] == 'X' ||
           inputBuffer[0] == 'c' || inputBuffer[0] == 'C' ||
           inputBuffer[0] == 's' || inputBuffer[0] == 'S')) {
        executeManualCommand(inputBuffer[0]);
      }
      else if (inputBuffer.length() > 0) {
        Serial.print("RX COMMAND: ");
        Serial.println(inputBuffer);
        handleCommand(inputBuffer);
      }
      inputBuffer = "";
      continue;
    }

    if (inputBuffer.length() == 0) inputBufferTime = millis();
    inputBuffer += c;

    if (inputBuffer.length() > 100) {
      Serial.println("ERROR: Input buffer overflow");
      inputBuffer = "";
    }
  }

  if (inputBuffer.length() == 1 && millis() - inputBufferTime >= 120) {
    char command = inputBuffer[0];
    if (command == 'e' || command == 'E' ||
        command == 'x' || command == 'X' ||
        command == 'c' || command == 'C' ||
        command == 's' || command == 'S') {
      executeManualCommand(command);
      inputBuffer = "";
    }
  }
}

// ============================================================
// SETUP
// ============================================================

void setup() {
  pixels.begin();
  pixels.clear();

  pixels.setBrightness(DEFAULT_BRIGHTNESS);

  for (uint8_t i = 0; i < NUMPIXELS; i++) {
    pixels.setPixelColor(i, pixels.Color(128, 0, 0));
  }

  pixels.show();

  Serial.begin(9600);
Serial.print("VBUS at boot: ");
Serial.println((USBSTA & (1 << VBUS)) != 0 ? 1 : 0);

  Wire.begin();
  Wire.setClock(100000);
  Wire.setTimeout(100);

  controlMode = ORBIT_MODE;

  updateStatusLED();

  Serial.println();
  Serial.println("MAGSCROLL CAD CONTROLLER");
  Serial.println("------------------------");

  if (!initializeAccelerometer()) {
    Serial.println("STOP: ADXL345 initialization failed.");

    while (true) {
      delay(1000);
    }
  }

  initializeEncoder();

  Mouse.begin();
  Keyboard.begin();

  releaseMouse();

  if (!calibrate()) {
    releaseMouse();

    Serial.println("STOP: Calibration failed.");

    while (true) {
      delay(1000);
    }
  }

  armed = false;
  arming = false;

  updateStatusLED();

  Serial.println();
  Serial.println("READY - DISARMED");
  Serial.println();

  Serial.println("e = Enable controller");
  Serial.println("x = Disable controller");
  Serial.println("c = Recalibrate");
  Serial.println("s = Show status");

  Serial.println();

  Serial.println("Double tap = Orbit / Pan");
  Serial.println("Rotate knob = Zoom");
}

// ============================================================
// MAIN LOOP
// ============================================================

void loop() {
  bool usbNowConnected = (USBSTA & (1 << VBUS)) != 0;

  if (usbWasConnected && !usbNowConnected) {
    // Cable pulled or host suspended: drop everything immediately.
    releaseMouse();
    armed = false;
    arming = false;
    updateStatusLED();
  }

  usbWasConnected = usbNowConnected;

  processSerial();

  unsigned long now = millis();

  if (now - lastTapRead >= TAP_INTERVAL) {
    checkDoubleTap(now);
    lastTapRead = now;
  }

  if (!armed) return;

  if (now - lastTiltRead >= TILT_INTERVAL) {
    updateTilt();
    lastTiltRead = now;
  }

  if (now - lastEncoderRead >= ENCODER_INTERVAL) {
    updateZoom();
    lastEncoderRead = now;
  }
}
