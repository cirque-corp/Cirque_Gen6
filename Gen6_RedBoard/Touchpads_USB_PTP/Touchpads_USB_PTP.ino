// Copyright (c) 2026 Cirque Corp. Restrictions apply. See: www.cirque.com/sw-license

// USB Precision Touchpad (PTP) Example
//   The Teensy passes each touchpad's own HID interface through to the PC over USB, so the PC
//   sees a Windows Precision Touchpad (cursor, tap, multi-finger gestures) for each touchpad,
//   instead of a mouse. Input reports are forwarded unchanged, and the PC's feature-report
//   requests (Device Capabilities, certification status, Input Mode, ...) are forwarded to the
//   right touchpad over I2C.
//
//   Works with one or two touchpads, on either connector. At start-up the sketch checks both
//   connectors and gives a USB interface only to the touchpads that answer.
//
//   You must select "Serial" from the "Tools > USB Type" menu. The sketch adds the touchpad
//   interfaces to that USB type itself (see usb_ptp_dev.c and usb_ptp_desc.c).

#include "API_C3.h"         /** < Provides API calls to interact with API_C3 firmware */
#include "API_Hardware.h"
#include "API_HostBus.h"    /** < Provides I2C connection to module */
#include "HID_Reports.h"
#include "I2C.h"
#include "usb_ptp.h"        /** < USB touchpad interfaces */
#include <string.h>

// The kit uses a Teensy 4.0 as the host, with two touchpad connectors. Every API_C3_, HB_ and
// usb_ptp_ function takes an I2C channel parameter that selects the touchpad:
//   Touchpad #1 - connector J7 - I2C channel 0 (Wire):  IO18_SDA, IO19_SCL, IO9_DR0
//   Touchpad #2 - connector J9 - I2C channel 1 (Wire1): IO17_SDA1, IO16_SCL1, IO7_DR1
// The Serial Monitor shows touchpad numbers (1 and 2, as printed on the board), which are the
// I2C channel + 1.
#define NUM_TOUCHPADS               USB_PTP_MAX_TOUCHPADS
#define HID_DESCRIPTOR_REGISTER     0x0020
#define TOUCHPAD_DETECT_TIMEOUT_MS  100   // how long to wait for a touchpad to answer at start-up
#define TOUCHPAD_STARTUP_TIMEOUT_MS 2000  // how long an answering touchpad may take to provide its HID descriptor
#define RESET_RESPONSE_TIMEOUT_MS   1000
#define TOUCHPAD_DIGIT_TIMEOUT_MS   20    // how long to wait for the touchpad number after a command
#define ALL_TOUCHPADS               0xFF  // command target: every connected touchpad
#define INVALID_TOUCHPAD            0xFE  // command target: a number that is not 1 or 2
#define INPUT_BUFFER_SIZE           (USB_PTP_MAX_INPUT_REPORT + 2)  // + 2-byte I2C-HID length
#define DTR_WARNING_INTERVAL_MS     10000 // how often the "DTR is off" note may repeat

// Serial Monitor output for the input reports forwarded to the PC. These are the same options,
// with the same defaults, as in the Touchpads_Embedded and Touchpads_USB_Mouse projects.
bool dataPrint_mode_g = true;     /** < toggle for printing decoded report data > */
bool eventPrint_mode_g = true;    /** < toggle for printing button and key events > */
bool rawDump_mode_g = false;      /** < toggle for printing raw HID packet bytes > */
bool decodeDebug_mode_g = true;   /** < toggle for detailed decode failure diagnostics > */
bool requestLog_mode_g = true;    /** < toggle for printing the PC's report requests > */

uint32_t decodeFailCount_g[USB_PTP_MAX_TOUCHPADS] = {0, 0};

typedef enum
{
  TOUCHPAD_OK,
  TOUCHPAD_NOT_CONNECTED,         // no answer on I2C
  TOUCHPAD_NO_HID_DESCRIPTOR,     // answered on I2C, but gave no valid HID descriptor
  TOUCHPAD_REPORT_DESC_TOO_LONG,
} TouchpadStatus_t;

typedef struct
{
  TouchpadStatus_t status;
  HIDDescriptor_t hidDescriptor;
  uint16_t inputReadLength;
  uint8_t reportDescriptor[USB_PTP_MAX_REPORT_DESC];
  uint32_t reportsForwarded;
  uint32_t reportsDropped;
  uint32_t hostRequests;
  uint32_t hostRequestsFailed;
} Touchpad_t;

static Touchpad_t touchpad_g[NUM_TOUCHPADS];
static uint8_t requestData_g[USB_PTP_MAX_CONTROL_REPORT];

static const uint8_t drMask_g[NUM_TOUCHPADS] = { DR0_MASK, DR1_MASK };

typedef struct
{
  bool pending;
  uint16_t timeStamp;
  uint8_t contactCount;
  uint8_t buttons;
  uint8_t packetCount;
  uint8_t maxSlotsPerPacket;
  PtpContact_t contacts[PTP_MAX_CONTACTS];
  bool contactReady[PTP_MAX_CONTACTS];
} PtpPrintFrame_t;

static PtpPrintFrame_t ptpPrintFrame_g[NUM_TOUCHPADS];
static void clearPtpPrintFrame(PtpPrintFrame_t *frame);
static uint8_t countActivePtpContacts(const PtpPrintFrame_t *frame);
static void printAndClearPtpFrame(uint8_t i2c_channel, PtpPrintFrame_t *frame);

/** @ingroup prevReports
    These reports store the state of the most recent reports by type, for each touchpad.
    Determining if an event occurred requires information about the previous state.
*/
HID_report_t prevMouseReport_g[NUM_TOUCHPADS];     /**< Most recent past Mouse report */
HID_report_t prevPtpReport_g[NUM_TOUCHPADS];       /**< Most recent past PTP report */
HID_report_t prevKeyboardReport_g[NUM_TOUCHPADS];  /**< Most recent past Keyboard report */

void printDecodeFailureDebug(uint8_t i2c_channel, const uint8_t* packet, uint8_t dr_status);

void setup()
{
  Serial.begin(115200);

  API_Hardware_init();       //Initialize board hardware

  delay(2);                  //delay for power up

  // initialize both i2c connections at 400kHz
  API_C3_init(PROJECT_I2C_FREQUENCY, CIRQUE_I2C_ADDR, PROJECT_I2C_FREQUENCY, CIRQUE_I2C_ADDR);

  // USB is not connected yet: the PC reads the report descriptors as soon as it is, so they must be ready first.
  // Only touchpads that answer on I2C are set up, so a missing touchpad doesn't delay start-up.
  detectTouchpads();
  for (uint8_t i2c_channel = 0; i2c_channel < NUM_TOUCHPADS; i2c_channel++)
  {
    Touchpad_t *touchpad = &touchpad_g[i2c_channel];
    if (touchpad->status == TOUCHPAD_OK)
    {
      touchpad->status = readTouchpadDescriptors(i2c_channel);
    }
    if (touchpad->status == TOUCHPAD_OK)
    {
      usb_ptp_set_report_descriptor(i2c_channel, touchpad->reportDescriptor, touchpad->hidDescriptor.wReportDescLength);
      initialize_saved_reports(i2c_channel); //initialize state for determining touch events
    }
  }
  usb_ptp_attach();

  // Give the Serial Monitor a moment to connect, but don't require it: the touchpads must work without it
  uint32_t start = millis();
  while (!Serial && (millis() - start) < 2000);

  Serial.println(F("Gen6 Touchpad Dev Kit - USB PTP Demo"));
  printBridgeStatus(false);  // the counts are always 0 here: loop() hasn't run yet
  Serial.println(F("Send 'h' for a list of commands"));
}

/*  The main structure of the loop is:
    When a touchpad's Data Ready line asserts, read its report and send it to the PC.
    When the PC asks for or sends a report, pass the request to the touchpad it is for.
    The rest is just a user interface to change various settings.
*/
void loop()
{
  uint8_t dr_status = API_C3_DR_Asserted();
  for (uint8_t i2c_channel = 0; i2c_channel < NUM_TOUCHPADS; i2c_channel++)
  {
    if ((touchpad_g[i2c_channel].status == TOUCHPAD_OK) && (dr_status & drMask_g[i2c_channel]))
    {
      forwardInputReport(i2c_channel, dr_status);
    }
  }
  serviceHostRequest();

  /* Handle incoming messages from user on serial */
  if (Serial.available())
  {
    warnIfNoDtr();
    char rxChar = Serial.read();
    if (rxChar != '\r' && rxChar != '\n' && rxChar != ' ')
    {
      processSerialCommand(rxChar);
    }
  }
}

/******** Touchpad detection and set-up ***********/

/** Checks both touchpad connectors with a quick I2C ping. Touchpads that answer get status
    TOUCHPAD_OK, the others TOUCHPAD_NOT_CONNECTED. A touchpad that is not connected costs at
    most TOUCHPAD_DETECT_TIMEOUT_MS. */
void detectTouchpads(void)
{
  bool answered[NUM_TOUCHPADS] = {false};
  uint32_t start = millis();
  bool allFound;
  do
  {
    allFound = true;
    for (uint8_t i2c_channel = 0; i2c_channel < NUM_TOUCHPADS; i2c_channel++)
    {
      if (!answered[i2c_channel])
      {
        answered[i2c_channel] = (i2cPing(i2c_channel, CIRQUE_I2C_ADDR) == 0);  // 0 = no error
        allFound = allFound && answered[i2c_channel];
      }
    }
  } while (!allFound && (millis() - start) < TOUCHPAD_DETECT_TIMEOUT_MS);

  for (uint8_t i2c_channel = 0; i2c_channel < NUM_TOUCHPADS; i2c_channel++)
  {
    touchpad_g[i2c_channel].status = answered[i2c_channel] ? TOUCHPAD_OK : TOUCHPAD_NOT_CONNECTED;
  }
}

/** Returns 0 if a device acknowledges its address on the given I2C channel, or the I2C error code. */
uint8_t i2cPing(uint8_t i2c_channel, uint8_t i2cAddr)
{
  // An address-only write: the device acknowledges if it is there
  I2C_beginTransmission(i2c_channel, i2cAddr);
  return I2C_endTransmission(i2c_channel, true);
}

/** Reads one touchpad's HID descriptor and report descriptor over I2C, the same way
    a PC's I2C-HID driver does, and leaves the touchpad freshly reset. */
TouchpadStatus_t readTouchpadDescriptors(uint8_t i2c_channel)
{
  Touchpad_t *touchpad = &touchpad_g[i2c_channel];
  touchpad->inputReadLength = INPUT_BUFFER_SIZE;

  uint32_t start = millis();
  while (!hidDescriptorValid(&touchpad->hidDescriptor))
  {
    if ((millis() - start) >= TOUCHPAD_STARTUP_TIMEOUT_MS)
    {
      return TOUCHPAD_NO_HID_DESCRIPTOR;
    }
    HB_HID_GetHidDescriptor(i2c_channel, HID_DESCRIPTOR_REGISTER, &touchpad->hidDescriptor);
    if (!hidDescriptorValid(&touchpad->hidDescriptor))
    {
      delay(100);
    }
  }

  if (touchpad->hidDescriptor.wReportDescLength > USB_PTP_MAX_REPORT_DESC)
  {
    return TOUCHPAD_REPORT_DESC_TOO_LONG;
  }

  // Start from a known state (default report mode, no leftover settings from a previous PC)
  HB_HID_Reset(i2c_channel);
  waitForResetResponse(i2c_channel);

  HB_HID_readRegister(i2c_channel, touchpad->hidDescriptor.wReportDescRegister, touchpad->reportDescriptor,
                      touchpad->hidDescriptor.wReportDescLength);

  touchpad->inputReadLength = touchpad->hidDescriptor.wMaxInputLength;
  if (touchpad->inputReadLength <= 2 || touchpad->inputReadLength > INPUT_BUFFER_SIZE)
  {
    touchpad->inputReadLength = INPUT_BUFFER_SIZE;
  }
  return TOUCHPAD_OK;
}

bool hidDescriptorValid(const HIDDescriptor_t *descriptor)
{
  return (descriptor->wHIDDescLength == 30) &&
         (descriptor->bcdVersion == 0x0100) &&
         (descriptor->wReportDescLength > 0);
}

/** After an I2C-HID reset, the touchpad asserts DR and returns a 2-byte zero-length report. */
void waitForResetResponse(uint8_t i2c_channel)
{
  uint8_t packet[INPUT_BUFFER_SIZE];
  uint32_t start = millis();
  while ((millis() - start) < RESET_RESPONSE_TIMEOUT_MS)
  {
    if (HB_DR_Asserted() & drMask_g[i2c_channel])
    {
      HB_readReport(i2c_channel, packet, sizeof(packet));
      if ((packet[0] | (packet[1] << 8)) == 0)
      {
        return;
      }
    }
  }
}

/******** Forwarding between the touchpads and USB ***********/

/** Reads one report from a touchpad and sends it to the PC without changing it. */
void forwardInputReport(uint8_t i2c_channel, uint8_t dr_status)
{
  Touchpad_t *touchpad = &touchpad_g[i2c_channel];
  uint8_t packet[INPUT_BUFFER_SIZE];
  memset(packet, 0, sizeof(packet));
  HB_readReport(i2c_channel, packet, touchpad->inputReadLength);

  uint16_t length = packet[0] | (packet[1] << 8);  // includes the 2 length bytes
  if (length <= 2)
  {
    return; // reset response or empty report: nothing for the PC
  }
  if (length > touchpad->inputReadLength)
  {
    touchpad->reportsDropped++;
    return;
  }

  const uint8_t *report = packet + 2;
  uint16_t reportLength = length - 2;
  if (usb_ptp_send_input_report(i2c_channel, report, reportLength) == 0)
  {
    touchpad->reportsForwarded++;
  }
  else
  {
    touchpad->reportsDropped++; // the PC hasn't configured the device yet, or isn't reading
  }

  // The report has already gone to the PC, so printing it doesn't delay the PC.
  // Nothing is printed (or decoded) while the Serial Monitor is closed.
  if (Serial)
  {
    printInputReport(i2c_channel, packet, length, dr_status);
  }
  else
  {
    warnIfNoDtr();
  }
}

/** Prints one input report (packet still has its 2-byte I2C-HID length at the start) using the
    same print options as the Touchpads_Embedded and Touchpads_USB_Mouse projects. */
void printInputReport(uint8_t i2c_channel, uint8_t *packet, uint16_t packetLength, uint8_t dr_status)
{
  if (rawDump_mode_g)
  {
    printRawHidPacket(i2c_channel, packet, packetLength);
  }

  HID_report_t report;
  if (!HID_decodeReport(packet, &report))
  {
    printTouchpadPrefix(i2c_channel);
    Serial.println(F("Decode failed"));
    decodeFailCount_g[i2c_channel]++;
    if (decodeDebug_mode_g)
    {
      printDecodeFailureDebug(i2c_channel, packet, dr_status);
    }
    return;
  }

  /* Interpret report from module */
  if (eventPrint_mode_g)
  {
    printEvent(i2c_channel, &report);
  }
  if (dataPrint_mode_g)
  {
    printDataReport(i2c_channel, &report);
  }
}

/** Passes a GET_REPORT or SET_REPORT from the PC to the touchpad it is for, and returns the answer. */
void serviceHostRequest(void)
{
  usb_ptp_request_t request;
  if (!usb_ptp_get_request(&request, requestData_g))
  {
    return;
  }

  uint8_t i2c_channel = request.touchpad;
  bool ok = false;
  uint16_t length = 0;
  if (i2c_channel >= NUM_TOUCHPADS)
  {
    usb_ptp_complete_request(&request, false, NULL, 0);
    return;
  }
  if (request.isSet)
  {
    ok = HB_HID_setReport(i2c_channel, request.reportType, request.reportID, requestData_g, request.length);
    usb_ptp_complete_request(&request, ok, NULL, 0);
  }
  else
  {
    length = HB_HID_getReport(i2c_channel, request.reportType, request.reportID, requestData_g, request.length);
    ok = (length > 0);
    usb_ptp_complete_request(&request, ok, requestData_g, length);
  }

  Touchpad_t *touchpad = &touchpad_g[i2c_channel];
  touchpad->hostRequests++;
  if (!ok)
  {
    touchpad->hostRequestsFailed++;
  }

  if (requestLog_mode_g && Serial)
  {
    printTouchpadPrefix(i2c_channel);
    Serial.print(request.isSet ? F("PC SET_REPORT ") : F("PC GET_REPORT "));
    Serial.print(reportTypeName(request.reportType));
    Serial.print(F(" ID 0x"));
    if (request.reportID < 0x10) Serial.print('0');
    Serial.print(request.reportID, HEX);
    if (request.isSet)
    {
      printBytes(F(": "), requestData_g, request.length);
    }
    else if (ok)
    {
      Serial.print(F(" -> "));
      Serial.print(length);
      Serial.println(F(" bytes"));
    }
    if (!ok)
    {
      Serial.println(F("  Failed: the touchpad did not respond"));
    }
  }
}

const __FlashStringHelper *reportTypeName(uint8_t reportType)
{
  switch (reportType)
  {
    case HB_HID_REPORT_TYPE_INPUT:   return F("Input");
    case HB_HID_REPORT_TYPE_OUTPUT:  return F("Output");
    case HB_HID_REPORT_TYPE_FEATURE: return F("Feature");
    default:                         return F("Unknown");
  }
}

/******** Serial commands ***********/

/** Touch data and PC requests are only printed while the serial monitor asserts DTR (that is
    what `if (Serial)` checks on a Teensy), so that printing never slows down forwarding when no
    serial monitor is reading. Some serial monitors leave DTR off by default: they can send
    commands and see the replies, but no touch data. This prints a note about that, at most once
    every DTR_WARNING_INTERVAL_MS, when a command or touch report arrives while DTR is off. */
void warnIfNoDtr(void)
{
  static bool shownBefore = false;
  static uint32_t lastShownMs = 0;
  if (Serial)
  {
    shownBefore = false;  // DTR is on: the next time it is off, say so straight away
    return;
  }
  if (shownBefore && (millis() - lastShownMs) < DTR_WARNING_INTERVAL_MS)
  {
    return;
  }
  // With no serial monitor open, nothing reads the USB serial port, so its transmit buffers
  // fill up and the next write would wait for them. Only print while there is room, so the
  // note never delays forwarding.
  if (Serial.availableForWrite() == 0)
  {
    return;
  }
  shownBefore = true;
  lastShownMs = millis();
  Serial.println(F("Note: the serial monitor is not asserting DTR, so touch data and PC requests are"));
  Serial.println(F("not printed. Turn on DTR in the serial monitor's settings (in some it is a flow"));
  Serial.println(F("control setting, such as DTR/DSR), then reconnect if needed."));
}

/** Reads the optional touchpad number ('1' or '2') that may follow a touchpad command letter.
    Returns the I2C channel of that touchpad, ALL_TOUCHPADS if no number follows, or
    INVALID_TOUCHPAD for any other digit. Waits briefly, because the number may arrive a moment
    after the command letter (the Serial Monitor sends the whole line at once). */
uint8_t readTouchpadNumber(void)
{
  uint32_t start = millis();
  while (!Serial.available() && (millis() - start) < TOUCHPAD_DIGIT_TIMEOUT_MS);
  if (!Serial.available())
  {
    return ALL_TOUCHPADS;
  }
  int next = Serial.peek();
  if (next < '0' || next > '9')
  {
    return ALL_TOUCHPADS;  // not a number: leave it for the next command
  }
  Serial.read();
  if (next >= '1' && next < ('1' + NUM_TOUCHPADS))
  {
    return next - '1';     // touchpad number 1 or 2 -> I2C channel 0 or 1
  }
  return INVALID_TOUCHPAD;
}

void processSerialCommand(char rxChar)
{
  // Commands that are not for a particular touchpad
  switch(rxChar)
  {
    case 'i':
        printBridgeStatus(true);
        return;

    //Print modes
    case 'd':
        Serial.println(F("Data Printing turned on"));
        dataPrint_mode_g = true;
        return;

    case 'D':
        Serial.println(F("Data Printing turned off"));
        dataPrint_mode_g = false;
        return;

    case 'e':
        Serial.println(F("Event Printing turned on"));
        eventPrint_mode_g = true;
        return;

    case 'E':
        Serial.println(F("Event Printing turned off"));
        eventPrint_mode_g = false;
        return;

    case 'x':
        Serial.println(F("Raw HID packet dump turned on"));
        rawDump_mode_g = true;
        return;

    case 'X':
        Serial.println(F("Raw HID packet dump turned off"));
        rawDump_mode_g = false;
        return;

    case 'z':
        Serial.println(F("Decode debug diagnostics turned on"));
        decodeDebug_mode_g = true;
        return;

    case 'Z':
        Serial.println(F("Decode debug diagnostics turned off"));
        decodeDebug_mode_g = false;
        return;

    case 'v':
        Serial.println(F("PC Request Printing Enabled"));
        requestLog_mode_g = true;
        return;

    case 'V':
        Serial.println(F("PC Request Printing Disabled"));
        requestLog_mode_g = false;
        return;

    case 'h':
    case 'H':
    case '?':
        printHelpTable();
        return;

    case 'a':
    case 'A':
    case 'p':
    case 'm':
    case 'r':
    case 'f':
    case 'F':
    case 's':
    case 'g':
    case 'G':
        break;  // touchpad commands, handled below

    default:
        if (rxChar >= '0' && rxChar <= '9')
        {
          Serial.print(F("A touchpad number goes right after a command letter, for example 'a"));
          Serial.print(rxChar);
          Serial.println(F("'. Send 'h' for a list of commands."));
        }
        else
        {
          Serial.print(F("Invalid command: '"));
          Serial.print(rxChar);
          Serial.println(F("'. Send 'h' for a list of commands."));
        }
        return;
  }

  // Touchpad commands: no number = every connected touchpad, 1 or 2 = that touchpad only
  uint8_t target = readTouchpadNumber();
  if (target == INVALID_TOUCHPAD)
  {
    Serial.println(F("The touchpad number must be 1 or 2. Send 'h' for a list of commands."));
    return;
  }

  bool anySent = false;
  for (uint8_t i2c_channel = 0; i2c_channel < NUM_TOUCHPADS; i2c_channel++)
  {
    if (target != ALL_TOUCHPADS && target != i2c_channel)
    {
      continue;
    }
    if (touchpad_g[i2c_channel].status != TOUCHPAD_OK)
    {
      if (target != ALL_TOUCHPADS)
      {
        printTouchpadPrefix(i2c_channel);
        Serial.print(F("Touchpad #"));
        Serial.print(i2c_channel + 1);
        Serial.println(F(" was not set up at start-up. Send 'i' for details."));
      }
      continue;
    }
    processTouchpadCommand(rxChar, i2c_channel);
    anySent = true;
  }
  if (!anySent && target == ALL_TOUCHPADS)
  {
    Serial.println(F("No touchpads connected. Send 'i' for details."));
  }
}

/** Runs one touchpad command on the touchpad at i2c_channel. */
void processTouchpadCommand(char rxChar, uint8_t i2c_channel)
{
  switch(rxChar)
  {
    case 'a':
    case 'A':
    case 'p':
        printTouchpadPrefix(i2c_channel);
        Serial.println(F("Setting PTP/Absolute Mode..."));
        printDoneOrFailed(API_C3_setPtpMode(i2c_channel));
        break;

    case 'm':
    case 'r':
        printTouchpadPrefix(i2c_channel);
        Serial.println(F("Setting Mouse/Relative Mode..."));
        printDoneOrFailed(API_C3_setRelativeMode(i2c_channel));
        break;

    case 'f':
        printTouchpadPrefix(i2c_channel);
        Serial.println(F("Enabling Feed..."));
        printDoneOrFailed(API_C3_enableFeed(i2c_channel));
        break;

    case 'F':
        printTouchpadPrefix(i2c_channel);
        Serial.println(F("Disabling Feed..."));
        printDoneOrFailed(API_C3_disableFeed(i2c_channel));
        break;

    case 's':
        systemInfo_t sysInfo;
        API_C3_readSystemInfo(i2c_channel, &sysInfo);
        printSystemInfo(i2c_channel, &sysInfo);
        break;

    case 'g':
        printHidDescriptor(i2c_channel, &touchpad_g[i2c_channel].hidDescriptor);
        break;

    case 'G':
        printReportDescriptor(i2c_channel);
        break;
  }
}

void printDoneOrFailed(bool ok)
{
  Serial.println(ok ? F("Done") : F("Failed")); // Failed: hardware timeout (did the module disconnect?)
}

/******** Functions for Printing ***********/

/** Prints the label that starts every line about one touchpad: [TP1] or [TP2] */
void printTouchpadPrefix(uint8_t i2c_channel)
{
  Serial.print(F("[TP"));
  Serial.print(i2c_channel + 1);
  Serial.print(F("] "));
}

void printHelpTable(void)
{
  Serial.println(F("Available Commands (case sensitive)"));
  Serial.println(F("Touchpad commands go to every connected touchpad. To send one to a single"));
  Serial.println(F("touchpad, add its number (1 or 2), for example 'a2' for Touchpad #2 only."));
  Serial.println();
  Serial.println(F("a, A, p\t-\tSet to PTP/Absolute Mode"));
  Serial.println(F("r, m\t-\tSet to Mouse/Relative Mode"));
  Serial.println(F("\t\t(On Windows and Linux, the PC's touchpad driver sets the mode"));
  Serial.println(F("\t\t and may override this command)"));
  Serial.println(F("f\t-\tEnable Feed (default)"));
  Serial.println(F("F\t-\tDisable Feed"));
  Serial.println(F("s\t-\tPrint System Info"));
  Serial.println(F("g\t-\tPrint HID Descriptor"));
  Serial.println(F("G\t-\tPrint Report Descriptor"));
  Serial.println();
  Serial.println(F("i\t-\tPrint USB Bridge Status (all touchpads)"));
  Serial.println(F("h, H, ?\t-\tPrint this Table"));
  Serial.println(F("d\t-\tTurn on Data Printing (default)"));
  Serial.println(F("D\t-\tTurn off Data Printing"));
  Serial.println(F("e\t-\tTurn on Event Printing (default)"));
  Serial.println(F("E\t-\tTurn off Event Printing"));
  Serial.println(F("z\t-\tTurn on decode failure diagnostics (default)"));
  Serial.println(F("Z\t-\tTurn off decode failure diagnostics"));
  Serial.println(F("x\t-\tTurn on raw HID packet dump"));
  Serial.println(F("X\t-\tTurn off raw HID packet dump"));
  Serial.println(F("v\t-\tTurn on PC Request Printing (default)"));
  Serial.println(F("V\t-\tTurn off PC Request Printing"));
}

void printBridgeStatus(bool printCounts)
{
  bool anyOk = false;
  for (uint8_t i2c_channel = 0; i2c_channel < NUM_TOUCHPADS; i2c_channel++)
  {
    const Touchpad_t *touchpad = &touchpad_g[i2c_channel];
    printTouchpadPrefix(i2c_channel);
    Serial.print(F("Touchpad #"));
    Serial.print(i2c_channel + 1);
    switch (touchpad->status)
    {
      case TOUCHPAD_OK:
        anyOk = true;
        Serial.print(F(" found, VID 0x"));
        Serial.print(touchpad->hidDescriptor.wVendorID, HEX);
        Serial.print(F(" PID 0x"));
        Serial.print(touchpad->hidDescriptor.wProductID, HEX);
        Serial.print(F(", report descriptor "));
        Serial.print(touchpad->hidDescriptor.wReportDescLength);
        Serial.print(F(" bytes, USB interface "));
        Serial.println(usb_ptp_interface_number(i2c_channel));
        if (touchpad->hidDescriptor.wMaxInputLength > INPUT_BUFFER_SIZE)
        {
          Serial.println(F("  Warning: the touchpad's longest input report is too long to forward"));
        }
        break;
      case TOUCHPAD_NOT_CONNECTED:
        Serial.println(F(" not connected, so it has no USB interface."));
        break;
      case TOUCHPAD_NO_HID_DESCRIPTOR:
        Serial.println(F(" answered on I2C but gave no valid HID descriptor, so it has no USB interface."));
        Serial.println(F("  Check the touchpad connection and firmware, then reset the Teensy."));
        break;
      case TOUCHPAD_REPORT_DESC_TOO_LONG:
        Serial.print(F("'s report descriptor ("));
        Serial.print(touchpad->hidDescriptor.wReportDescLength);
        Serial.println(F(" bytes) is longer than USB_PTP_MAX_REPORT_DESC, so it has no USB interface."));
        break;
    }
    if (printCounts && touchpad->status == TOUCHPAD_OK)
    {
      Serial.print(F("  Reports forwarded: "));
      Serial.print(touchpad->reportsForwarded);
      Serial.print(F(", dropped: "));
      Serial.println(touchpad->reportsDropped);
      Serial.print(F("  PC report requests: "));
      Serial.print(touchpad->hostRequests);
      Serial.print(F(", failed: "));
      Serial.println(touchpad->hostRequestsFailed);
    }
  }
  if (!anyOk)
  {
    Serial.println(F("No touchpads connected, so only USB Serial is enabled."));
    Serial.println(F("Check the touchpad connections, then reset the Teensy."));
  }
  Serial.print(F("USB: "));
  Serial.println(usb_ptp_configured() ? F("configured by the PC") : F("not configured"));
}

void printSystemInfo(uint8_t i2c_channel, systemInfo_t* sysInfo)
{
  printTouchpadPrefix(i2c_channel);
  Serial.println(F("System Information"));
  Serial.print(F("Hardware ID:\t0x"));
  Serial.println(sysInfo->hardwareId, HEX);
  Serial.print(F("Firmware ID:\t0x"));
  Serial.println(sysInfo->firmwareId, HEX);
  Serial.print(F("Vendor ID:\t0x"));
  Serial.println(sysInfo->vendorId, HEX);
  Serial.print(F("Product ID:\t0x"));
  Serial.println(sysInfo->productId, HEX);
  Serial.print(F("Version ID:\t0x"));
  Serial.println(sysInfo->versionId, HEX);
  Serial.println();
}

void printHidDescriptor(uint8_t i2c_channel, HIDDescriptor_t* hidDescriptor)
{
  printTouchpadPrefix(i2c_channel);
  Serial.println(F("HID Descriptor"));
  Serial.print(F("wHIDDescLength:\t\t"));
  Serial.println(hidDescriptor->wHIDDescLength);
  Serial.print(F("bcdVersion:\t\t0x"));
  Serial.println(hidDescriptor->bcdVersion, HEX);
  Serial.print(F("wReportDescLength:\t"));
  Serial.println(hidDescriptor->wReportDescLength);
  Serial.print(F("wReportDescRegister:\t0x"));
  Serial.println(hidDescriptor->wReportDescRegister, HEX);
  Serial.print(F("wInputRegister:\t\t0x"));
  Serial.println(hidDescriptor->wInputRegister, HEX);
  Serial.print(F("wMaxInputLength:\t"));
  Serial.println(hidDescriptor->wMaxInputLength);
  Serial.print(F("wCommandRegister:\t0x"));
  Serial.println(hidDescriptor->wCommandRegister, HEX);
  Serial.print(F("wDataRegister:\t\t0x"));
  Serial.println(hidDescriptor->wDataRegister, HEX);
  Serial.print(F("wVendorID:\t\t0x"));
  Serial.println(hidDescriptor->wVendorID, HEX);
  Serial.print(F("wProductID:\t\t0x"));
  Serial.println(hidDescriptor->wProductID, HEX);
  Serial.print(F("wVersionID:\t\t0x"));
  Serial.println(hidDescriptor->wVersionID, HEX);
  Serial.println();
}

// Prints the report descriptor the PC is given for one touchpad, 16 bytes per line, so it can
// be pasted into a HID descriptor parser.
void printReportDescriptor(uint8_t i2c_channel)
{
  const Touchpad_t *touchpad = &touchpad_g[i2c_channel];
  printTouchpadPrefix(i2c_channel);
  Serial.print(F("Report Descriptor ("));
  Serial.print(touchpad->hidDescriptor.wReportDescLength);
  Serial.println(F(" bytes)"));
  for (uint16_t i = 0; i < touchpad->hidDescriptor.wReportDescLength; i++)
  {
    if (touchpad->reportDescriptor[i] < 0x10) Serial.print('0');
    Serial.print(touchpad->reportDescriptor[i], HEX);
    Serial.print((i % 16 == 15) ? '\n' : ' ');
  }
  Serial.println();
}

void printBytes(const __FlashStringHelper *label, const uint8_t *bytes, uint16_t length)
{
  Serial.print(label);
  for (uint16_t i = 0; i < length; i++)
  {
    if (bytes[i] < 0x10) Serial.print('0');
    Serial.print(bytes[i], HEX);
    Serial.print(' ');
  }
  Serial.println();
}

/******** Decoded report printing (shared with Touchpads_Embedded and Touchpads_USB_Mouse) ***********/

void printRawHidPacket(uint8_t i2c_channel, const uint8_t* packet, uint16_t packetLength)
{
  char strBuf[60];
  printTouchpadPrefix(i2c_channel);
  sprintf(strBuf, "RAW[%u]:", packetLength);
  Serial.println(strBuf);

  for(uint16_t i = 0; i < packetLength; i++)
  {
    if((i % 16) == 0)
    {
      sprintf(strBuf, "  %02u:", i);
      Serial.print(strBuf);
    }

    sprintf(strBuf, " %02X", packet[i]);
    Serial.print(strBuf);

    if(((i % 16) == 15) || (i == (packetLength - 1)))
    {
      Serial.println();
    }
  }
}

void printDecodeFailureDebug(uint8_t i2c_channel, const uint8_t* packet, uint8_t dr_status)
{
  uint16_t packetLength = ((uint16_t)packet[1] << 8) | packet[0];
  uint8_t reportId = packet[2];
  uint8_t touchpad = i2c_channel + 1;

  Serial.printf("[TP%u] Decode failure #%lu\n", touchpad, (unsigned long)decodeFailCount_g[i2c_channel]);
  Serial.printf("[TP%u] DR status at read: %u\n", touchpad, dr_status);
  Serial.printf("[TP%u] Packet length from header: %u (max expected %u)\n", touchpad, packetLength, PROJECT_MAX_PACKET_SIZE);
  Serial.printf("[TP%u] Report ID from header: 0x%02X\n", touchpad, reportId);

  if(packetLength == 0 || packetLength > PROJECT_MAX_PACKET_SIZE)
  {
    Serial.printf("[TP%u] Possible cause: invalid report length in packet header\n", touchpad);
  }
  if((reportId != PTP_REPORT_ID) && (reportId != MOUSE_REPORT_ID) && (reportId != KEY_REPORT_ID))
  {
    Serial.printf("[TP%u] Possible cause: unexpected report ID (not PTP/MOUSE/KEYBOARD)\n", touchpad);
  }

  Serial.printf("[TP%u] First 12 packet bytes:\n", touchpad);
  for(uint8_t i = 0; i < 12 && i < PROJECT_MAX_PACKET_SIZE; i++)
  {
    Serial.printf("%02X ", packet[i]);
  }
  Serial.println();
}

/** Prints the information stored in a HID_report_t struct to serial */
void printDataReport(uint8_t i2c_channel, HID_report_t * report)
{
  //Use reportID to determine how to decode the report
  switch(report->reportID)
  {
    case MOUSE_REPORT_ID:
        printMouseReport(i2c_channel, report);
        break;
    case PTP_REPORT_ID:
        printPtpReport(i2c_channel, report);
        break;
    case KEY_REPORT_ID:
        printKeyboardReport(i2c_channel, report);
        break;
    default:
        printTouchpadPrefix(i2c_channel);
        Serial.println(F("Error: Unknown Report ID"));
  }
}

/**************************************************************/
/*********** KEYBOARD MODIFIER AND KEYCODE HELPERS ************/

/** Prints modifier key names based on modifier byte */
void printModifierNames(uint8_t modifiers)
{
  bool anyModifier = false;

  if (modifiers & 0x01) { Serial.print(F("L_CTRL(0x01) ")); anyModifier = true; }
  if (modifiers & 0x02) { Serial.print(F("L_SHIFT(0x02) ")); anyModifier = true; }
  if (modifiers & 0x04) { Serial.print(F("L_ALT(0x04) ")); anyModifier = true; }
  if (modifiers & 0x08) { Serial.print(F("L_GUI(0x08) ")); anyModifier = true; }
  if (modifiers & 0x10) { Serial.print(F("R_CTRL(0x10) ")); anyModifier = true; }
  if (modifiers & 0x20) { Serial.print(F("R_SHIFT(0x20) ")); anyModifier = true; }
  if (modifiers & 0x40) { Serial.print(F("R_ALT(0x40) ")); anyModifier = true; }
  if (modifiers & 0x80) { Serial.print(F("R_GUI(0x80) ")); anyModifier = true; }

  if (!anyModifier) { Serial.print(F("NONE(0x00) ")); }
}

/** Prints keycode name based on USB HID keycode */
void printKeycodeName(uint8_t keycode)
{
  char strBuf[30];

  // Alphanumeric keys (0x04-0x1D = A-Z, 0x1E-0x27 = 1-0)
  if (keycode >= 0x04 && keycode <= 0x1D) {
    sprintf(strBuf, "%c(0x%02X)", (keycode == 0x04 ? 'A' : 'A' + (keycode - 0x04)), keycode);
    Serial.print(strBuf);
  }
  else if (keycode >= 0x1E && keycode <= 0x27) {
    uint8_t num = (keycode == 0x27 ? 0 : 1 + (keycode - 0x1E));
    sprintf(strBuf, "%d(0x%02X)", num, keycode);
    Serial.print(strBuf);
  }
  // Special keys
  else {
    const char* name = "";
    switch(keycode) {
      case 0x28: name = "ENTER"; break;
      case 0x29: name = "ESC"; break;
      case 0x2A: name = "BACKSPACE"; break;
      case 0x2B: name = "TAB"; break;
      case 0x2C: name = "SPACE"; break;
      case 0x2D: name = "MINUS"; break;
      case 0x2E: name = "EQUALS"; break;
      case 0x2F: name = "L_BRACKET"; break;
      case 0x30: name = "R_BRACKET"; break;
      case 0x31: name = "BACKSLASH"; break;
      case 0x33: name = "SEMICOLON"; break;
      case 0x34: name = "APOSTROPHE"; break;
      case 0x35: name = "BACKTICK"; break;
      case 0x36: name = "COMMA"; break;
      case 0x37: name = "PERIOD"; break;
      case 0x38: name = "SLASH"; break;
      case 0x39: name = "CAPS_LOCK"; break;
      case 0x3A: name = "F1"; break;
      case 0x3B: name = "F2"; break;
      case 0x3C: name = "F3"; break;
      case 0x3D: name = "F4"; break;
      case 0x3E: name = "F5"; break;
      case 0x3F: name = "F6"; break;
      case 0x40: name = "F7"; break;
      case 0x41: name = "F8"; break;
      case 0x42: name = "F9"; break;
      case 0x43: name = "F10"; break;
      case 0x44: name = "F11"; break;
      case 0x45: name = "F12"; break;
      case 0x46: name = "PRINT_SCREEN"; break;
      case 0x47: name = "SCROLL_LOCK"; break;
      case 0x48: name = "PAUSE"; break;
      case 0x49: name = "INSERT"; break;
      case 0x4A: name = "HOME"; break;
      case 0x4B: name = "PAGE_UP"; break;
      case 0x4C: name = "DELETE"; break;
      case 0x4D: name = "END"; break;
      case 0x4E: name = "PAGE_DOWN"; break;
      case 0x4F: name = "RIGHT"; break;
      case 0x50: name = "LEFT"; break;
      case 0x51: name = "DOWN"; break;
      case 0x52: name = "UP"; break;
      case 0x53: name = "NUM_LOCK"; break;
      case 0x54: name = "KP_DIVIDE"; break;
      case 0x55: name = "KP_MULTIPLY"; break;
      case 0x56: name = "KP_MINUS"; break;
      case 0x57: name = "KP_PLUS"; break;
      case 0x58: name = "KP_ENTER"; break;
      case 0x59: name = "KP_1"; break;
      case 0x5A: name = "KP_2"; break;
      case 0x5B: name = "KP_3"; break;
      case 0x5C: name = "KP_4"; break;
      case 0x5D: name = "KP_5"; break;
      case 0x5E: name = "KP_6"; break;
      case 0x5F: name = "KP_7"; break;
      case 0x60: name = "KP_8"; break;
      case 0x61: name = "KP_9"; break;
      case 0x62: name = "KP_0"; break;
      case 0x63: name = "KP_PERIOD"; break;
      default: sprintf(strBuf, "UNKNOWN(0x%02X)", keycode); Serial.print(strBuf); return;
    }
    sprintf(strBuf, "%s(0x%02X)", name, keycode);
    Serial.print(strBuf);
  }
}

/** Prints the information stored in a mouse report to serial */
void printMouseReport(uint8_t i2c_channel, HID_report_t* report)
{
  char strBuf[50];
  uint8_t buttons = report->mouse.buttons;
  printTouchpadPrefix(i2c_channel);
  sprintf(strBuf,"ReportID: 0x%02X",report->reportID);
  Serial.print(strBuf);
  sprintf(strBuf,", Buttons: %c%c%c",((buttons & 1)?'L':'_'),((buttons & 4)?'C':'_'),((buttons & 2)?'R':'_'));
  Serial.print(strBuf);
  sprintf(strBuf,", X_Delta: %4d",report->mouse.xDelta);
  Serial.print(strBuf);
  sprintf(strBuf,", Y_Delta: %4d",report->mouse.yDelta);
  Serial.print(strBuf);
  sprintf(strBuf,", Scroll Delta: %2d",report->mouse.scrollDelta);
  Serial.print(strBuf);
  if (report->reportLength >= 8)
  {
    sprintf(strBuf,", Pan Delta: %3d",report->mouse.panDelta);
    Serial.print(strBuf);
  }
  Serial.println();
}

/** Prints the information stored in a keyboard report to serial */
void printKeyboardReport(uint8_t i2c_channel, HID_report_t* report)
{
  char strBuf[50];
  printTouchpadPrefix(i2c_channel);
  sprintf(strBuf,"ReportID: 0x%02X",report->reportID);
  Serial.print(strBuf);
  Serial.print(F(", Modifiers: "));
  printModifierNames(report->keyboard.modifier1);
  Serial.print(F(", Keycodes:"));
  for (uint8_t i = 0; i < 6; i++)
  {
    if(report->keyboard.keycode[i] != 0)
    {
      Serial.print(F(" "));
      printKeycodeName(report->keyboard.keycode[i]);
    }
  }
  Serial.println();
}

static void clearPtpPrintFrame(PtpPrintFrame_t *frame)
{
  frame->pending = false;
  frame->timeStamp = 0;
  frame->contactCount = 0;
  frame->buttons = 0;
  frame->packetCount = 0;
  frame->maxSlotsPerPacket = 0;
  for (uint8_t i = 0; i < PTP_MAX_CONTACTS; i++)
  {
    frame->contacts[i].contactID = i;
    frame->contacts[i].confidence = 0;
    frame->contacts[i].tip = 0;
    frame->contacts[i].x = 0;
    frame->contacts[i].y = 0;
    frame->contactReady[i] = false;
  }
}

static uint8_t countActivePtpContacts(const PtpPrintFrame_t *frame)
{
  uint8_t activeContacts = 0;
  for (uint8_t i = 0; i < PTP_MAX_CONTACTS; i++)
  {
    if (frame->contactReady[i] && frame->contacts[i].tip)
    {
      activeContacts++;
    }
  }
  return activeContacts;
}

static void printAndClearPtpFrame(uint8_t i2c_channel, PtpPrintFrame_t *frame)
{
  char strBuf[50];
  bool printedAnyContact = false;

  printTouchpadPrefix(i2c_channel);
  sprintf(strBuf, "ReportID: 0x%02X", PTP_REPORT_ID);
  Serial.print(strBuf);
  sprintf(strBuf, ", Time: %5d", frame->timeStamp);
  Serial.print(strBuf);
  sprintf(strBuf, ", Buttons: %d", frame->buttons);
  Serial.print(strBuf);
  sprintf(strBuf, ", Contact Count: %d", frame->contactCount);
  Serial.print(strBuf);
  Serial.println();

  for (uint8_t i = 0; i < PTP_MAX_CONTACTS; i++)
  {
    if (frame->contactReady[i] && frame->contacts[i].tip)
    {
      printedAnyContact = true;
      sprintf(strBuf, "  Contact[%d]", i);
      Serial.print(strBuf);
      sprintf(strBuf, ": ID=%d", frame->contacts[i].contactID);
      Serial.print(strBuf);
      sprintf(strBuf, ", Tip=%d", frame->contacts[i].tip);
      Serial.print(strBuf);
      sprintf(strBuf, ", Confidence=%d", frame->contacts[i].confidence);
      Serial.print(strBuf);
      sprintf(strBuf, ", X=%4d", frame->contacts[i].x);
      Serial.print(strBuf);
      sprintf(strBuf, ", Y=%4d", frame->contacts[i].y);
      Serial.print(strBuf);
      Serial.println();
    }
  }

  if (!printedAnyContact)
  {
    Serial.println(F("  No active contacts in frame"));
  }

  clearPtpPrintFrame(frame);
}

/** Collects the PTP reports that make up one frame (one time stamp) and prints the frame
    once all of its contacts have arrived. */
void printPtpReport(uint8_t i2c_channel, HID_report_t * report)
{
  if (i2c_channel >= NUM_TOUCHPADS)
  {
    return;
  }

  PtpPrintFrame_t *frame = &ptpPrintFrame_g[i2c_channel];
  if (!frame->pending)
  {
    clearPtpPrintFrame(frame);
    frame->pending = true;
    frame->timeStamp = report->ptp.timeStamp;
  }
  else if (report->ptp.timeStamp != frame->timeStamp)
  {
    printAndClearPtpFrame(i2c_channel, frame);
    frame->pending = true;
    frame->timeStamp = report->ptp.timeStamp;
  }

  frame->packetCount++;
  frame->buttons |= report->ptp.buttons;
  if (report->ptp.contactCount > frame->contactCount)
  {
    frame->contactCount = report->ptp.contactCount;
  }
  if (report->ptp.decodedContactSlots > frame->maxSlotsPerPacket)
  {
    frame->maxSlotsPerPacket = report->ptp.decodedContactSlots;
  }

  for (uint8_t i = 0; i < report->ptp.decodedContactSlots; i++)
  {
    PtpContact_t *contact = &report->ptp.contacts[i];
    bool hasContactData = (contact->confidence != 0) || (contact->tip != 0) || (contact->x != 0) || (contact->y != 0);
    if (!hasContactData)
    {
      continue;
    }

    int8_t index = -1;
    for (uint8_t slot = 0; slot < PTP_MAX_CONTACTS; slot++)
    {
      if (frame->contactReady[slot] && (frame->contacts[slot].contactID == contact->contactID))
      {
        index = (int8_t)slot;
        break;
      }
    }

    if (index < 0)
    {
      for (uint8_t slot = 0; slot < PTP_MAX_CONTACTS; slot++)
      {
        if (!frame->contactReady[slot])
        {
          index = (int8_t)slot;
          break;
        }
      }
    }

    if (index >= 0)
    {
      frame->contacts[index] = *contact;
      frame->contactReady[index] = true;
    }
  }

  uint8_t activeContacts = countActivePtpContacts(frame);
  bool frameComplete = false;

  if (frame->contactCount == 0)
  {
    frameComplete = true;
  }
  else if (activeContacts >= frame->contactCount)
  {
    frameComplete = true;
  }
  else if (frame->maxSlotsPerPacket > 0)
  {
    uint8_t expectedPackets = (frame->contactCount + frame->maxSlotsPerPacket - 1) / frame->maxSlotsPerPacket;
    if ((expectedPackets > 1) && (frame->packetCount >= expectedPackets))
    {
      frameComplete = true;
    }
  }

  if (frameComplete)
  {
    printAndClearPtpFrame(i2c_channel, frame);
  }
}

/**************************************************************/
/*************** FUNCTIONS FOR PRINTING EVENTS ****************/

/** Prints all the events that correspond to cur_report.
    Determines which printing function to use from the reportID */
void printEvent(uint8_t i2c_channel, HID_report_t* cur_report)
{
  switch( cur_report->reportID)
  {
    case MOUSE_REPORT_ID:
      printMouseReportEvents(i2c_channel, cur_report, &prevMouseReport_g[i2c_channel]);
      prevMouseReport_g[i2c_channel] = *cur_report;
      break;
    case PTP_REPORT_ID:
      printPtpReportEvents(i2c_channel, cur_report, &prevPtpReport_g[i2c_channel]);
      prevPtpReport_g[i2c_channel] = *cur_report;
      break;
    case KEY_REPORT_ID:
      printKeyboardReportEvents(i2c_channel, cur_report, &prevKeyboardReport_g[i2c_channel]);
      prevKeyboardReport_g[i2c_channel] = *cur_report;
      break;
    default:
      printTouchpadPrefix(i2c_channel);
      Serial.println(F("NOT VALID REPORT FOR EVENTS"));
      break;
  }
}

/** Prints all Mouse events.
    cur_report and prev_report should both be Mouse reports (relative mode)
    Mouse events are button presses/releases.*/
void printMouseReportEvents(uint8_t i2c_channel, HID_report_t* cur_report, HID_report_t* prev_report)
{
    if(prev_report->reportID == MOUSE_REPORT_ID)
    {
        printButtonEvents(i2c_channel, cur_report, prev_report);
    }
}

void printPtpReportEvents(uint8_t i2c_channel, HID_report_t * cur_report, HID_report_t * prev_report)
{
    if(prev_report->reportID == PTP_REPORT_ID)
    {
        printButtonEvents(i2c_channel, cur_report, prev_report);
    }
}

void printKeyboardReportEvents(uint8_t i2c_channel, HID_report_t * cur_report, HID_report_t * prev_report)
{
    if(prev_report->reportID != KEY_REPORT_ID)
    {
        // No previous keyboard state to compare against
        return;
    }

    // Check for modifier changes
    if (cur_report->keyboard.modifier1 != prev_report->keyboard.modifier1 ||
        cur_report->keyboard.modifier2 != prev_report->keyboard.modifier2)
    {
        printTouchpadPrefix(i2c_channel);
        Serial.print(F("  Modifier change: "));
        printModifierNames(cur_report->keyboard.modifier1);
        Serial.print(F("(was "));
        printModifierNames(prev_report->keyboard.modifier1);
        Serial.println(F(")"));
    }

    // Check for new key presses
    for (uint8_t i = 0; i < 6; i++)
    {
        if (cur_report->keyboard.keycode[i] != 0)
        {
            bool foundInPrevious = false;
            for (uint8_t j = 0; j < 6; j++)
            {
                if (cur_report->keyboard.keycode[i] == prev_report->keyboard.keycode[j])
                {
                    foundInPrevious = true;
                    break;
                }
            }
            if (!foundInPrevious)
            {
                printTouchpadPrefix(i2c_channel);
                Serial.print(F("  Key pressed: "));
                printKeycodeName(cur_report->keyboard.keycode[i]);
                Serial.println();
            }
        }
    }

    // Check for key releases
    for (uint8_t i = 0; i < 6; i++)
    {
        if (prev_report->keyboard.keycode[i] != 0)
        {
            bool foundInCurrent = false;
            for (uint8_t j = 0; j < 6; j++)
            {
                if (prev_report->keyboard.keycode[i] == cur_report->keyboard.keycode[j])
                {
                    foundInCurrent = true;
                    break;
                }
            }
            if (!foundInCurrent)
            {
                printTouchpadPrefix(i2c_channel);
                Serial.print(F("  Key released: "));
                printKeycodeName(prev_report->keyboard.keycode[i]);
                Serial.println();
            }
        }
    }
}

/** Returns the button information in the passed in report.
    returns 0 if NULL or report is a keyboard report that does not
    have button data. */
uint8_t getButtonsFromReport(HID_report_t* report)
{
  if(report == NULL)
  {
    return 0;
  }
  switch(report->reportID)
  {
    case MOUSE_REPORT_ID:
      return report->mouse.buttons;
    case PTP_REPORT_ID:
      return report->ptp.buttons;
    default:
      return 0;
  }
}

/** Determines and prints if a button event (press or release) occurred between cur_report and prev_report.
    Demonstrates use of the API_C3_isButtonPressed function. */
void printButtonEvents(uint8_t i2c_channel, HID_report_t* cur_report, HID_report_t* prev_report)
{
    uint8_t currentButtons = getButtonsFromReport(cur_report);
    uint8_t prevButtons = getButtonsFromReport(prev_report);

    // XOR of the button fields shows what changed
    uint8_t changed_buttons = currentButtons ^ prevButtons;
    uint8_t mask = 1;
    for(uint8_t i = 1; i < 9; i++)
    {
        if(changed_buttons & mask)
        {
            printTouchpadPrefix(i2c_channel);
            Serial.print(F("Button "));
            Serial.print(i);
            if (API_C3_isButtonPressed(cur_report, mask))
            {
                Serial.println(F(" Pressed"));
            }
            else
            {
                Serial.println(F(" Released"));
            }
        }

        mask <<= 1;
    }
}

/** Initializes the reports used for keeping track of one touchpad's state.
    Each report will represent the most recent past report of
    its type. */
void initialize_saved_reports(uint8_t i2c_channel)
{
  prevMouseReport_g[i2c_channel].reportID = MOUSE_REPORT_ID;
  prevMouseReport_g[i2c_channel].mouse.buttons = 0x0;

  prevPtpReport_g[i2c_channel].reportID = PTP_REPORT_ID;
  prevPtpReport_g[i2c_channel].ptp.buttons = 0x0;
}

