#include <Arduino.h>
#include <Wire.h>

#define DS3231_I2C_ADDRESS 0x68

// Alarm 2 minutes register, unused as an alarm (alarm interrupts stay
// disabled). It is battery-backed, so it keeps the motor polarity across
// power cuts and resets: the movement only advances on alternating pulses.
const byte DS3231_REG_POLARITY = 0x0B;

// I2C transaction timeout. Motor switching noise can lock up the bus; without
// a timeout the loop would hang, possibly with a coil left energised.
const uint32_t I2C_TIMEOUT_US = 3000;

// Pin definitions
const uint8_t PIN_MOTOR_A  =  3; // motor coil A
const uint8_t PIN_MOTOR_B  = 12; // motor coil B
const uint8_t PIN_INDICATOR = 13; // LED indicator
const uint8_t PIN_AUTO_SW  =  5; // auto/manual switch (LOW = auto, connect to GND)
const uint8_t PIN_BTN_ADV  =  6; // manual advance button (HIGH = pressed)
const uint8_t PIN_BTN_STEP =  7; // single step button   (HIGH = pressed)

// DS3231 aging offset (register 0x10). Positive slows the oscillator,
// negative speeds it up. The datasheet's 0.1 ppm per LSB holds only for a
// genuine DS3231SN at 25 °C; clones and the DS3231M can step 3–4× coarser
// (≈0.37 ppm ≈ 1 s/month per LSB), so one integer value may be too coarse.
//
// Fractional trim: each minute the register is set to either A or B so
// that B is used for DS3231_AGING_B_PERCENT of all minutes. The effective
// offset is A + (B − A) × percent / 100. To calibrate:
//   percent ≈ 100 × drift_at_A / (drift_at_A + opposite_drift_at_B)
// Set the percent to 0 to use A alone.
const int8_t  DS3231_AGING_A         = -13; // runs slightly slow
const int8_t  DS3231_AGING_B         = -14; // runs slightly fast
const uint8_t DS3231_AGING_B_PERCENT =  52; // 0–100

// Timing constants (milliseconds)
const unsigned long PULSE_MS  = 700; // motor coil energise time
const unsigned long PAUSE_MS  = 300; // inter-pulse pause for manual advance
const unsigned long BLINK_MS  =  20; // per-second LED blink duration

// Pulse state machine
enum PulseState
{
  IDLE,
  PULSE_ACTIVE,
  PAUSE_AFTER
};
PulseState pulse_state = IDLE;
unsigned long pulse_start = 0;
bool pause_after = false; // true when a post-pulse pause is needed

bool pulse_fired = false; // motor already pulsed this minute
bool polarity = false;    // false = coil A next, true = coil B next
byte last_sec = 255;      // last observed RTC second

// ── DS3231 helpers ─────────────────────────────────────────────────────────

byte decToBcd(byte val) { return (val / 10 * 16) + (val % 10); }
byte bcdToDec(byte val) { return (val / 16 * 10) + (val % 16); }

byte readDS3231reg(byte reg)
{
  Wire.beginTransmission(DS3231_I2C_ADDRESS);
  Wire.write(reg);
  Wire.endTransmission();
  Wire.requestFrom(DS3231_I2C_ADDRESS, 1);
  return Wire.read();
}

void writeDS3231reg(byte reg, byte val)
{
  Wire.beginTransmission(DS3231_I2C_ADDRESS);
  Wire.write(reg);
  Wire.write(val);
  Wire.endTransmission();
}

// A new aging value only reaches the oscillator at the next temperature
// conversion; force one rather than waiting up to 64 s for the automatic one.
// When BSY is set a conversion is already running and the next automatic
// conversion applies the value.
void forceDS3231conversion()
{
  if (readDS3231reg(0x0F) & 0x04) // status: BSY
    return;
  writeDS3231reg(0x0E, readDS3231reg(0x0E) | 0x20); // control: CONV
}

int8_t aging_current = 0;
uint8_t aging_acc = 0; // Bresenham accumulator for the A/B split

void setDS3231aging(int8_t offset)
{
  writeDS3231reg(0x10, (byte)offset);
  forceDS3231conversion();
  aging_current = offset;
}

// Call once per minute: picks A or B so that B is spread evenly over
// DS3231_AGING_B_PERCENT of the minutes.
void trim_aging_minute()
{
  int8_t want = DS3231_AGING_A;
  aging_acc += DS3231_AGING_B_PERCENT;
  if (aging_acc >= 100)
  {
    aging_acc -= 100;
    want = DS3231_AGING_B;
  }
  if (want != aging_current)
    setDS3231aging(want);
}

void setDS3231time(byte second, byte minute, byte hour,
                   byte dayOfWeek, byte dayOfMonth, byte month, byte year)
{
  Wire.beginTransmission(DS3231_I2C_ADDRESS);
  Wire.write(0);
  Wire.write(decToBcd(second));
  Wire.write(decToBcd(minute));
  Wire.write(decToBcd(hour));
  Wire.write(decToBcd(dayOfWeek));
  Wire.write(decToBcd(dayOfMonth));
  Wire.write(decToBcd(month));
  Wire.write(decToBcd(year));
  Wire.endTransmission();
}

void readDS3231time(byte *second)
{
  Wire.beginTransmission(DS3231_I2C_ADDRESS);
  Wire.write(0);
  Wire.endTransmission();
  Wire.requestFrom(DS3231_I2C_ADDRESS, 1);
  *second = bcdToDec(Wire.read() & 0x7f);
}

// ── Non-blocking motor pulse ────────────────────────────────────────────────

// Start a single motor pulse. Pass with_pause=true for manual advance.
void start_pulse(bool high, bool with_pause)
{
  if (high)
  {
    digitalWrite(PIN_MOTOR_A, LOW);
    digitalWrite(PIN_MOTOR_B, HIGH);
  }
  else
  {
    digitalWrite(PIN_MOTOR_A, HIGH);
    digitalWrite(PIN_MOTOR_B, LOW);
  }
  digitalWrite(PIN_INDICATOR, HIGH);
  pulse_start = millis();
  pulse_state = PULSE_ACTIVE;
  pause_after = with_pause;
}

// Advance the pulse state machine — call every loop iteration.
void update_pulse()
{
  if (pulse_state == IDLE)
    return;

  unsigned long now = millis();
  unsigned long elapsed = now - pulse_start;

  if (pulse_state == PULSE_ACTIVE)
  {
    if (elapsed >= PULSE_MS)
    {
      digitalWrite(PIN_MOTOR_A, LOW);
      digitalWrite(PIN_MOTOR_B, LOW);
      digitalWrite(PIN_INDICATOR, LOW);
      if (pause_after)
      {
        pulse_state = PAUSE_AFTER;
        pulse_start = now;
      }
      else
      {
        pulse_state = IDLE;
      }
    }
  }
  else if (pulse_state == PAUSE_AFTER)
  {
    if (elapsed >= PAUSE_MS)
    {
      pulse_state = IDLE;
    }
  }
}

bool pulse_busy() { return pulse_state != IDLE; }

// Pulse with the next polarity and persist the one after it.
void fire_pulse(bool with_pause)
{
  start_pulse(polarity, with_pause);
  polarity = !polarity;
  writeDS3231reg(DS3231_REG_POLARITY, polarity ? 1 : 0);
}

// ── Non-blocking per-second blink ───────────────────────────────────────────

bool          blink_active = false;
unsigned long blink_start  = 0;

void start_blink()
{
  if (pulse_busy()) return; // motor pulse owns the indicator — skip
  digitalWrite(PIN_INDICATOR, HIGH);
  blink_start  = millis();
  blink_active = true;
}

void update_blink()
{
  if (blink_active && millis() - blink_start >= BLINK_MS) {
    digitalWrite(PIN_INDICATOR, LOW);
    blink_active = false;
  }
}

// ── Arduino entry points ────────────────────────────────────────────────────

void setup()
{
  Wire.begin();
  Wire.setWireTimeout(I2C_TIMEOUT_US, true);
  pinMode(PIN_MOTOR_A, OUTPUT);
  pinMode(PIN_MOTOR_B, OUTPUT);
  pinMode(PIN_INDICATOR, OUTPUT);
  pinMode(PIN_AUTO_SW, INPUT);
  pinMode(PIN_BTN_ADV, INPUT);
  pinMode(PIN_BTN_STEP, INPUT);

  setDS3231aging(DS3231_AGING_A);
  polarity = readDS3231reg(DS3231_REG_POLARITY) & 0x01;

  // To set RTC time: uncomment, upload once, then comment out again.
  // setDS3231time(0, 0, 12, 4, 5, 3, 26);  // 12:00:00, Wed, Mar 5, 2026
}

void loop()
{
  update_pulse(); // always advance pulse state machine first
  update_blink(); // advance per-second blink state machine

  // The RTC runs in every mode, so the aging trim does too.
  byte second;
  readDS3231time(&second);
  bool new_second = second != last_sec;
  last_sec = second;

  if (new_second && second == 0)
    trim_aging_minute();

  if (digitalRead(PIN_AUTO_SW) == LOW)
  {
    // ── Automatic mode: pulse motor once per minute at second == 0 ──
    if (new_second)
      start_blink();

    if (second == 1)
      pulse_fired = false;

    if (second == 0 && !pulse_fired && !pulse_busy())
    {
      fire_pulse(false);
      pulse_fired = true;
    }
  }
  else if (digitalRead(PIN_BTN_ADV) == HIGH && !pulse_busy())
  {
    // ── Manual advance: one step with post-pulse pause ──
    fire_pulse(true);
  }
  else if (digitalRead(PIN_BTN_STEP) == HIGH && !pulse_busy())
  {
    // ── Single step + reset RTC ──
    fire_pulse(false);
    setDS3231time(0, 0, 0, 1, 1, 1, 26);
  }
}
