#include <Arduino.h>
#include <FS.h>
#include <SD_MMC.h>
#include <esp_log.h>
#include <string>
#include <iostream>
#include <fstream>
#include "busEntry.h"

#define SD_CLK_PIN 5
#define SD_CMD_PIN 4
#define SD_DAT0_PIN 6
#define SD_DETECT_PIN 7

#define PWR_3V3_EN 0

static const char* TEST_PATH  = "/input.txt";

static const char* LOG = "/Log.txt";

#define MOUNT_POINT "/sdcard"

static const char *SDCARD = "SD Card";
static const char *ERROR = "Error";

// Ramps up the 3.3 V peripheral rail (IO0, active low). SDInitialize() also does this.
void power3v3Enable();

bool SDInitialize();
bool fileWrite(std::string& data);
bool fileWrite(const char* data);
bool fileWrite(int data);
bool fileWrite(busArray& array);

bool fileRead();
bool SDClose();