#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_ADDR 0x3C
#define MPU_ADDR  0x68

Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);

// --- Game Grid Settings (16x7 tiles of 8x8 px + 8px top HUD) ---
const uint8_t COLS = 16;
const uint8_t ROWS = 7;
const uint8_t TILE = 8;
const uint8_t Y_OFFSET = 8;

// 0 = Empty, 1 = Wall, 2 = Dot, 3 = Power Pellet
const uint8_t LEVEL_TEMPLATE[ROWS][COLS] PROGMEM = {
  {1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1},
  {1,3,2,2,2,2,1,2,2,1,2,2,2,2,3,1},
  {1,2,1,1,2,2,2,2,2,2,2,2,1,1,2,1},
  {1,2,2,2,2,1,1,0,0,1,1,2,2,2,2,1},
  {1,2,1,1,2,2,2,2,2,2,2,2,1,1,2,1},
  {1,2,2,2,2,1,2,2,2,2,1,2,2,2,2,1},
  {1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1}
};

uint8_t grid[ROWS][COLS];

// Directions: 0=None, 1=Up, 2=Down, 3=Left, 4=Right
enum Dir { DIR_NONE = 0, DIR_UP = 1, DIR_DOWN = 2, DIR_LEFT = 3, DIR_RIGHT = 4 };
const int8_t DX[5] = {0, 0, 0, -1, 1};
const int8_t DY[5] = {0, -1, 1, 0, 0};
const uint8_t OPPOSITE_DIR[5] = {DIR_NONE, DIR_DOWN, DIR_UP, DIR_RIGHT, DIR_LEFT};

// Player state (pixel coordinates relative to maze)
int16_t pacX, pacY;
uint8_t pacDir = DIR_NONE;
uint8_t nextDir = DIR_NONE;
uint8_t mouthFrame = 0;

// Ghost state
struct Ghost {
  int16_t x, y;
  uint8_t dir;
  bool smart; // true = chaser, false = random patrol
};
Ghost ghosts[2];

// Game stats
uint16_t score = 0;
uint8_t lives = 3;
uint8_t pelletsLeft = 0;
uint16_t frightTimer = 0;

// Hardware & Recovery status
bool oledConnected = false;
bool mpuConnected = false;
unsigned long lastCheckMs = 0;

// Tilt sensitivity threshold (1g ~= 16384; ~3500 is ~12 degrees of tilt)
const int16_t TILT_THRESHOLD = 3500;

// --- Hardware Initialization & Recovery ---
bool pingI2C(uint8_t addr) {
  Wire.beginTransmission(addr);
  return (Wire.endTransmission() == 0);
}

bool initOLED() {
  if (!pingI2C(OLED_ADDR)) return false;
  if (display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {
    display.setTextSize(1);
    display.setTextColor(SSD1306_WHITE);
    return true;
  }
  return false;
}

bool initMPU() {
  if (!pingI2C(MPU_ADDR)) return false;
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(0x6B); // PWR_MGMT_1 register
  Wire.write(0x00); // Wake up MPU6050
  if (Wire.endTransmission() != 0) return false;
  return true;
}

void checkHardwareRecovery() {
  // Check OLED connection; re-run init sequence if reconnected
  bool oledNow = pingI2C(OLED_ADDR);
  if (!oledNow) {
    oledConnected = false;
  } else if (!oledConnected) {
    oledConnected = initOLED();
  }

  // Check MPU6050 connection; wake from sleep if reconnected
  bool mpuNow = pingI2C(MPU_ADDR);
  if (!mpuNow) {
    mpuConnected = false;
  } else if (!mpuConnected) {
    mpuConnected = initMPU();
  }
}

// --- Read Tilt Input from MPU6050 ---
void readTiltInput() {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(0x3B); // ACCEL_XOUT_H
  if (Wire.endTransmission(false) != 0) {
    mpuConnected = false;
    return;
  }

  uint8_t count = Wire.requestFrom((uint8_t)MPU_ADDR, (uint8_t)4, (uint8_t)true);
  if (count < 4) {
    mpuConnected = false;
    return;
  }

  int16_t ax = (Wire.read() << 8) | Wire.read();
  int16_t ay = (Wire.read() << 8) | Wire.read();

  if (abs(ax) > TILT_THRESHOLD || abs(ay) > TILT_THRESHOLD) {
    if (abs(ax) > abs(ay)) {
      nextDir = (ax > 0) ? DIR_UP : DIR_DOWN;
    } else {
      nextDir = (ay < 0) ? DIR_RIGHT : DIR_LEFT;
    }
  }
}

// --- Game Setup & Reset ---
void resetPositions() {
  pacX = 7 * TILE;
  pacY = 5 * TILE;
  pacDir = DIR_NONE;
  nextDir = DIR_NONE;

  ghosts[0] = {7 * TILE, 3 * TILE, DIR_UP, true};
  ghosts[1] = {8 * TILE, 3 * TILE, DIR_UP, false};
}

void loadLevel() {
  pelletsLeft = 0;
  for (uint8_t r = 0; r < ROWS; r++) {
    for (uint8_t c = 0; c < COLS; c++) {
      uint8_t cell = pgm_read_byte(&LEVEL_TEMPLATE[r][c]);
      grid[r][c] = cell;
      if (cell == 2 || cell == 3) pelletsLeft++;
    }
  }
  frightTimer = 0;
  resetPositions();
}

void resetGame() {
  score = 0;
  lives = 3;
  loadLevel();
}

bool canMove(int16_t px, int16_t py, uint8_t dir) {
  if (dir == DIR_NONE) return false;
  int8_t col = (px / TILE) + DX[dir];
  int8_t row = (py / TILE) + DY[dir];
  if (col < 0 || col >= COLS || row < 0 || row >= ROWS) return false;
  return (grid[row][col] != 1);
}

// --- Game Logic Update ---
void updatePlayer() {
  // Turn only when aligned to the 8x8 tile grid
  if (pacX % TILE == 0 && pacY % TILE == 0) {
    uint8_t col = pacX / TILE;
    uint8_t row = pacY / TILE;

    // Collect dots or power pellets
    if (grid[row][col] == 2) {
      grid[row][col] = 0;
      score += 10;
      pelletsLeft--;
    } else if (grid[row][col] == 3) {
      grid[row][col] = 0;
      score += 50;
      pelletsLeft--;
      frightTimer = 140; // ~7 seconds at 20 FPS
    }

    if (pelletsLeft == 0) {
      loadLevel();
      return;
    }

    // Apply buffered tilt direction if open
    if (canMove(pacX, pacY, nextDir)) {
      pacDir = nextDir;
    } else if (!canMove(pacX, pacY, pacDir)) {
      pacDir = DIR_NONE;
    }
  }

  // Move 2 pixels per frame
  pacX += DX[pacDir] * 2;
  pacY += DY[pacDir] * 2;
  mouthFrame = (mouthFrame + 1) % 6;
}

void updateGhosts() {
  for (uint8_t i = 0; i < 2; i++) {
    Ghost &g = ghosts[i];

    // Pick direction at tile intersections
    if (g.x % TILE == 0 && g.y % TILE == 0) {
      uint8_t validDirs[4];
      uint8_t validCount = 0;

      for (uint8_t d = 1; d <= 4; d++) {
        if (d != OPPOSITE_DIR[g.dir] && canMove(g.x, g.y, d)) {
          validDirs[validCount++] = d;
        }
      }

      if (validCount == 0) {
        // Dead-end fallback
        g.dir = OPPOSITE_DIR[g.dir];
      } else if (g.smart && validCount > 1) {
        // Chaser AI: minimize distance to Pac-Man (or maximize if frightened)
        uint8_t bestDir = validDirs[0];
        int16_t bestDist = (frightTimer > 0) ? -32000 : 32000;

        for (uint8_t j = 0; j < validCount; j++) {
          uint8_t d = validDirs[j];
          int16_t nx = g.x + DX[d] * TILE;
          int16_t ny = g.y + DY[d] * TILE;
          int16_t dist = abs(nx - pacX) + abs(ny - pacY);

          if ((frightTimer > 0 && dist > bestDist) || (frightTimer == 0 && dist < bestDist)) {
            bestDist = dist;
            bestDir = d;
          }
        }
        g.dir = bestDir;
      } else {
        g.dir = validDirs[random(validCount)];
      }
    }

    // Ghosts move 1px per frame (slightly slower than Pac-Man)
    g.x += DX[g.dir];
    g.y += DY[g.dir];

    // Check collision with Pac-Man
    if (abs(g.x - pacX) < 6 && abs(g.y - pacY) < 6) {
      if (frightTimer > 0) {
        score += 100;
        g.x = (7 + i) * TILE;
        g.y = 3 * TILE;
        g.dir = DIR_UP;
      } else {
        lives--;
        if (lives == 0) {
          if (oledConnected) {
            display.clearDisplay();
            display.setCursor(34, 24);
            display.print(F("GAME OVER"));
            display.setCursor(28, 38);
            display.print(F("Score: "));
            display.print(score);
            display.display();
          }
          delay(2500);
          resetGame();
          return;
        } else {
          delay(600);
          resetPositions();
          return;
        }
      }
    }
  }
}

// --- Rendering ---
void drawGame() {
  if (!oledConnected) return;

  display.clearDisplay();

  // Top HUD Bar
  display.setCursor(0, 0);
  display.print(F("S:"));
  display.print(score);

  // Show active buffered tilt arrow in center of HUD
  display.setCursor(58, 0);
  const char dirArrows[5] = {'-', '^', 'v', '<', '>'};
  display.print(dirArrows[nextDir]);

  // Lives indicator on top right
  for (uint8_t i = 0; i < lives; i++) {
    display.fillCircle(122 - (i * 8), 3, 2, SSD1306_WHITE);
  }

  // If MPU6050 wire came loose, pause gameplay and show alert
  if (!mpuConnected) {
    display.drawRect(10, 20, 108, 28, SSD1306_WHITE);
    display.setCursor(18, 26);
    display.print(F("MPU6050 LOOSE!"));
    display.setCursor(18, 36);
    display.print(F("Check SDA/SCL"));
    display.display();
    return;
  }

  // Draw Maze Walls & Pellets
  for (uint8_t r = 0; r < ROWS; r++) {
    for (uint8_t c = 0; c < COLS; c++) {
      int16_t sx = c * TILE;
      int16_t sy = r * TILE + Y_OFFSET;
      uint8_t cell = grid[r][c];

      if (cell == 1) {
        display.drawRect(sx, sy, TILE, TILE, SSD1306_WHITE);
      } else if (cell == 2) {
        display.drawPixel(sx + 3, sy + 3, SSD1306_WHITE);
        display.drawPixel(sx + 4, sy + 4, SSD1306_WHITE);
      } else if (cell == 3) {
        // Blinking power pellet
        if ((millis() / 200) % 2 == 0) {
          display.fillCircle(sx + 3, sy + 3, 2, SSD1306_WHITE);
        }
      }
    }
  }

  // Draw Pac-Man
  int16_t pxCenter = pacX + 3;
  int16_t pyCenter = pacY + Y_OFFSET + 3;
  display.fillCircle(pxCenter, pyCenter, 3, SSD1306_WHITE);
  if (mouthFrame < 3 && pacDir != DIR_NONE) {
    // Carve mouth wedge in movement direction
    display.drawLine(pxCenter, pyCenter, pxCenter + DX[pacDir] * 3, pyCenter + DY[pacDir] * 3, SSD1306_BLACK);
    if (DX[pacDir] != 0) {
      display.drawPixel(pxCenter + DX[pacDir] * 3, pyCenter - 1, SSD1306_BLACK);
      display.drawPixel(pxCenter + DX[pacDir] * 3, pyCenter + 1, SSD1306_BLACK);
    } else {
      display.drawPixel(pxCenter - 1, pyCenter + DY[pacDir] * 3, SSD1306_BLACK);
      display.drawPixel(pxCenter + 1, pyCenter + DY[pacDir] * 3, SSD1306_BLACK);
    }
  }

  // Draw Ghosts
  for (uint8_t i = 0; i < 2; i++) {
    int16_t gx = ghosts[i].x + 1;
    int16_t gy = ghosts[i].y + Y_OFFSET + 1;
    if (frightTimer > 0) {
      // Hollow outline when frightened
      display.drawRoundRect(gx, gy, 6, 6, 2, SSD1306_WHITE);
    } else {
      display.fillRoundRect(gx, gy, 6, 6, 2, SSD1306_WHITE);
      display.drawPixel(gx + 1, gy + 2, SSD1306_BLACK);
      display.drawPixel(gx + 4, gy + 2, SSD1306_BLACK);
    }
  }

  display.display();
}

void setup() {
  Wire.begin();
  Wire.setClock(400000); // Fast 400kHz I2C

  // Critical: Prevent Wire.endTransmission() from hanging forever if wires disconnect mid-byte
  #if defined(WIRE_HAS_TIMEOUT)
    Wire.setWireTimeout(3000, true);
  #endif

  randomSeed(analogRead(A0));

  oledConnected = initOLED();
  mpuConnected = initMPU();
  resetGame();
}

void loop() {
  unsigned long now = millis();

  // Periodically check I2C health and re-initialize disconnected devices
  if (now - lastCheckMs >= 250) {
    lastCheckMs = now;
    checkHardwareRecovery();
  }

  if (mpuConnected) {
    readTiltInput();
  }

  if (mpuConnected) {
    if (frightTimer > 0) frightTimer--;
    updatePlayer();
    updateGhosts();
  }

  drawGame();
  delay(45); // ~20 FPS pacing
}
