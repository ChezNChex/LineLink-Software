#include "SD_Logging.h"

static void power3v3On() {
    ledcAttach(PWR_3V3_EN, 20000, 8);
    for (int duty = 255; duty >= 0; duty -= 5) {
        ledcWrite(PWR_3V3_EN, duty);
        delay(2);
    }
    ledcDetach(PWR_3V3_EN);
    pinMode(PWR_3V3_EN, OUTPUT);
    digitalWrite(PWR_3V3_EN, LOW);
}

static void listRoot() {
    File root = SD_MMC.open("/");
    if (!root || !root.isDirectory()) {
        Serial.println("[ERROR] Could not open root directory.");
        return;
    }
    Serial.println("Files on card:");
    for (File f = root.openNextFile(); f; f = root.openNextFile()) {
        Serial.printf("  %s%s  (%u bytes)\n", f.name(), f.isDirectory() ? "/" : "",
                      (unsigned)f.size());
    }
    Serial.println();
}

void power3v3Enable(){
    power3v3On();
}

bool activeSDCard(){
    return SD_MMC.cardType() != CARD_NONE;
}

bool SDInitialize(){
    pinMode(SD_DETECT_PIN, INPUT_PULLUP);
    power3v3On();
    vTaskDelay(pdMS_TO_TICKS(1000));
    ESP_LOGI(SDCARD, "Card detect (IO%d) reads: %s\n", SD_DETECT_PIN, digitalRead(SD_DETECT_PIN) ? "HIGH" : "LOW");
    SD_MMC.setPins(SD_CLK_PIN, SD_CMD_PIN, SD_DAT0_PIN);

    if (!SD_MMC.begin("/sdcard", true, false, SDMMC_FREQ_DEFAULT)) {
        ESP_LOGE(ERROR, "SD card mount failed.");
        ESP_LOGE(ERROR, "Card must be MBR + FAT32 (not GPT, not exFAT).");
        return false;
    }

    ESP_LOGI(SDCARD, "SD card mounted.");
    ESP_LOGI(SDCARD, "Card size: %llu MB\n\n", SD_MMC.cardSize() / (1024 * 1024));

    listRoot();

    // If there is no input file yet, create one so the test has something to read.
    if (!SD_MMC.exists(TEST_PATH)) {
        ESP_LOGI(SDCARD, "%s not found, creating a sample one...\n", TEST_PATH);
        File f = SD_MMC.open(TEST_PATH, FILE_WRITE);
        if (f) {
            f.println("Hello from the input file!");
            f.println("This line was created by the Walter SD test.");
            f.close();
        }
    }

    File in = SD_MMC.open(TEST_PATH, FILE_READ);
    if (!in) {
        ESP_LOGE(ERROR, "Could not open %s for reading.\n", TEST_PATH);
        return false;
    }
    String contents = in.readString();
    in.close();

    ESP_LOGI(SDCARD, "----%s (%u bytes) ----\n", TEST_PATH, contents.length());
    ESP_LOGI(SDCARD, "%s", contents.c_str());
    ESP_LOGI(SDCARD, "\n---- end ----\n");

    /*
    File out = SD_MMC.open(OUTPUT_PATH, FILE_WRITE);
    if (!out) {
        ESP_LOGE(ERROR, "[ERROR] Could not open %s for writing.\n", OUTPUT_PATH);
        return false;
    }
    out.printf("Copied from %s by Walter at %lu ms uptime:\n", INPUT_PATH, millis());
    out.print(contents);
    out.close();
    ESP_LOGI(SDCARD, "Wrote %s\n\n", OUTPUT_PATH);
    File check = SD_MMC.open(OUTPUT_PATH, FILE_READ);
    if (check) {
        ESP_LOGI(SDCARD, "---- %s ----\n", OUTPUT_PATH);
        //while (check.available()) ESP_LOGI(SDCARD, check.read());
        while (check.available()) Serial.write(check.read());
        ESP_LOGI(SDCARD, "---- end ----");
        check.close();
    }
    */
    //SD_MMC.end();
    ESP_LOGI(SDCARD, "Test Completed.");
   return true;
}

bool fileCheck(const char* path){
    if (!activeSDCard()) {
        return false;
    }
    return SD_MMC.exists(path);
}

bool fileWrite(std::string& data){
    if (!activeSDCard()) {
        return false;
    }
    File log = SD_MMC.open(LOG, FILE_APPEND);
    if (log) {
        log.printf("%s\n", data.c_str());
        return true;
    }
    return false;       // Failed to find or create file
}

bool fileWrite(const char* data){
    if (!activeSDCard()) {
        return false;
    }
    File log = SD_MMC.open(LOG, FILE_APPEND);
    if (log) {
        log.println(data);
        return true;
    }
    return false;       // Failed to find or create file
}

bool fileWrite(int data){
    if (!activeSDCard()) {
        return false;
    }
    File log = SD_MMC.open(LOG, FILE_APPEND);
    if (log) {
        log.printf("Bytes received on modem from HTTP POST response: %d\n", data);
        return true;
    }
    return false;       // Failed to find or create file
}

bool fileWrite(busArray& array){
    if (!activeSDCard()) {
        return false;
    }
    File log = SD_MMC.open(LOG, FILE_APPEND);
    if (log) {
        for (int i = 0; i < array.size(); i++){
            log.printf("Route: %s, ETA: %d min(s)\n", array.getRoute(i).c_str(), array.getETA(i));
        } 
        return true;
    }
    return false;       // Failed to find or create file
}

bool fileRead(){
    if (!activeSDCard()) {
        return false;
    }
    if (!fileCheck(LOG)){
        ESP_LOGE(SDCARD, "Log file not detected.");
    } else {
        File log = SD_MMC.open(LOG, FILE_READ);
        while (log.available()) Serial.write(log.read());
        log.close();
    }
    return true;
}

bool SDClose(){
    if (activeSDCard()){
        SD_MMC.end();
        ESP_LOGI(SDCARD, "SD Card unmounted.");
        return true;
    }
    ESP_LOGE(SDCARD, "No card exists."); // Shouldn't be possible to trigger this unless no card is inserted.
    return false;
}
