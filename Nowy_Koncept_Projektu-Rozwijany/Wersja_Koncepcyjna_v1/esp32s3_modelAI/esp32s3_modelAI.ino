
/*****************************************************************************
 * | File         :   esp32s3_modelAI.ino
 * | Author       :   Piotr Majchrzak
 * | Project      :   Smart Cabinet System
 * | Function     :   Real-time AI gesture recognition
 * | Info         :
 * |                 Dual-core AI processing, MJPEG streaming,
 * |                 green detection boxes and gesture tracking.
 * ----------------
 * | This version :   V1.3
 * | Date         :   2026-12-14
 * | Hardware     :   Waveshare ESP32-S3-CAM OV5640 Rev1.1
 * | AI Model     :   GestureAI V3 - FOMO INT8
 * | Framework    :   Arduino / Edge Impulse / FreeRTOS
 * | Status       :   Prototype
 *
 ******************************************************************************/

#include <WiFi.h>
#include "esp_camera.h"
#include "esp_http_server.h"
#include "img_converters.h"
#include "esp_heap_caps.h"
#include "Wire.h"
#include "io_extension.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include <GestureAI_V3_inferencing.h>

// ==========================================
// WIFI ACCESS POINT
// ==========================================

const char* ssid = "GestureAI";
const char* password = "GestureAI2026";

// ==========================================
// CONFIGURATION
// ==========================================

#define AI_THRESHOLD       0.85f
#define REQUIRED_FRAMES    3
#define UNLOCK_TIME        15000UL

#define AI_DELAY           20
#define STREAM_DELAY       10
#define JPEG_QUALITY       15

#define CAM_WIDTH          320
#define CAM_HEIGHT         240

#define AI_WIDTH           EI_CLASSIFIER_INPUT_WIDTH
#define AI_HEIGHT          EI_CLASSIFIER_INPUT_HEIGHT

#define MAX_JPEG_SIZE      (128 * 1024)
#define MAX_BOXES          10

// ==========================================
// CAMERA PINS
// ==========================================

#define CAM_PIN_D0         45
#define CAM_PIN_D1         47
#define CAM_PIN_D2         48
#define CAM_PIN_D3         46
#define CAM_PIN_D4         42
#define CAM_PIN_D5         40
#define CAM_PIN_D6         39
#define CAM_PIN_D7         21

#define CAM_PIN_XCLK       38
#define CAM_PIN_PCLK       41
#define CAM_PIN_VSYNC      17
#define CAM_PIN_HREF       18
#define CAM_PIN_SDA        8
#define CAM_PIN_SCL        7

// ==========================================
// DATA STRUCTURES
// ==========================================

struct DetectionBox {

    int x;
    int y;
    int width;
    int height;

    float confidence;
};

struct AIState {

    bool ready;
    bool detected;
    bool unlocked;
    bool armed;

    float confidence;
    float fps;

    uint32_t inferenceMs;
    uint32_t unlockStarted;
    uint32_t lastResult;

    int consecutiveFrames;
    int missingFrames;
    int boxCount;

    DetectionBox boxes[MAX_BOXES];
};

AIState aiState = {};

// ==========================================
// SHARED MEMORY
// ==========================================

uint8_t* jpegBuffer = nullptr;
uint8_t* aiJpegBuffer = nullptr;
uint8_t* rgbBuffer = nullptr;
uint8_t* aiBuffer = nullptr;

size_t jpegLength = 0;

uint32_t frameID = 0;

float cameraFPS = 0;

SemaphoreHandle_t frameMutex = nullptr;
SemaphoreHandle_t stateMutex = nullptr;

httpd_handle_t webServer = nullptr;
httpd_handle_t streamServer = nullptr;

bool cameraReady = false;

// ==========================================
// CAMERA INITIALIZATION
// ==========================================

bool initCamera() {

    Serial.println("[CAM] Initializing OV5640");

    DEV_I2C_Init();
    IO_EXTENSION_Init();
    IO_EXTENSION_Output(IO_EXTENSION_IO_6, 1);

    delay(200);

    camera_config_t config = {};

    config.ledc_channel = LEDC_CHANNEL_0;
    config.ledc_timer = LEDC_TIMER_0;

    config.pin_d0 = CAM_PIN_D0;
    config.pin_d1 = CAM_PIN_D1;
    config.pin_d2 = CAM_PIN_D2;
    config.pin_d3 = CAM_PIN_D3;
    config.pin_d4 = CAM_PIN_D4;
    config.pin_d5 = CAM_PIN_D5;
    config.pin_d6 = CAM_PIN_D6;
    config.pin_d7 = CAM_PIN_D7;

    config.pin_xclk = CAM_PIN_XCLK;
    config.pin_pclk = CAM_PIN_PCLK;
    config.pin_vsync = CAM_PIN_VSYNC;
    config.pin_href = CAM_PIN_HREF;

    config.pin_sccb_sda = CAM_PIN_SDA;
    config.pin_sccb_scl = CAM_PIN_SCL;

    config.pin_pwdn = -1;
    config.pin_reset = -1;

    config.xclk_freq_hz = 20000000;

    config.pixel_format = PIXFORMAT_JPEG;
    config.frame_size = FRAMESIZE_QVGA;

    config.jpeg_quality = JPEG_QUALITY;

    config.fb_count = 2;

    config.fb_location = CAMERA_FB_IN_PSRAM;
    config.grab_mode = CAMERA_GRAB_LATEST;

    esp_err_t err = esp_camera_init(&config);

    if (err != ESP_OK) {

        Serial.printf(
            "[CAM] Error: 0x%x\n",
            err
        );

        return false;
    }

    Serial.println("[CAM] Camera ready");

    return true;
}

// ==========================================
// MEMORY INITIALIZATION
// ==========================================

bool initMemory() {

    if (!psramFound()) {

        Serial.println("[MEM] PSRAM not found");

        return false;
    }

    jpegBuffer = (uint8_t*)ps_malloc(
        MAX_JPEG_SIZE
    );

    aiJpegBuffer = (uint8_t*)ps_malloc(
        MAX_JPEG_SIZE
    );

    rgbBuffer = (uint8_t*)ps_malloc(
        CAM_WIDTH * CAM_HEIGHT * 3
    );

    aiBuffer = (uint8_t*)ps_malloc(
        AI_WIDTH * AI_HEIGHT * 3
    );

    frameMutex = xSemaphoreCreateMutex();
    stateMutex = xSemaphoreCreateMutex();

    if (
        !jpegBuffer ||
        !aiJpegBuffer ||
        !rgbBuffer ||
        !aiBuffer ||
        !frameMutex ||
        !stateMutex
    ) {

        Serial.println("[MEM] Allocation failed");

        return false;
    }

    Serial.printf(
        "[MEM] Free PSRAM: %u bytes\n",
        ESP.getFreePsram()
    );

    return true;
}

// ==========================================
// CAMERA TASK - CORE 0
// ==========================================

void cameraTask(void* parameter) {

    uint32_t frames = 0;
    uint32_t lastUpdate = millis();

    Serial.printf(
        "[CAM] Running on core %d\n",
        xPortGetCoreID()
    );

    while (true) {

        camera_fb_t* fb = esp_camera_fb_get();

        if (!fb) {

            vTaskDelay(pdMS_TO_TICKS(20));

            continue;
        }

        if (
            fb->len <= MAX_JPEG_SIZE &&
            fb->width == CAM_WIDTH &&
            fb->height == CAM_HEIGHT
        ) {

            if (
                xSemaphoreTake(
                    frameMutex,
                    pdMS_TO_TICKS(50)
                ) == pdTRUE
            ) {

                memcpy(
                    jpegBuffer,
                    fb->buf,
                    fb->len
                );

                jpegLength = fb->len;

                frameID++;
                frames++;

                uint32_t elapsed =
                    millis() - lastUpdate;

                if (elapsed >= 1000) {

                    cameraFPS =
                        frames * 1000.0f / elapsed;

                    frames = 0;
                    lastUpdate = millis();
                }

                xSemaphoreGive(frameMutex);
            }
        }

        esp_camera_fb_return(fb);

        vTaskDelay(1);
    }
}

// ==========================================
// IMAGE RESIZE - FIT LONGEST AXIS
// ==========================================

void resizeForAI() {

    memset(
        aiBuffer,
        0,
        AI_WIDTH * AI_HEIGHT * 3
    );

    float scale = min(
        (float)AI_WIDTH / CAM_WIDTH,
        (float)AI_HEIGHT / CAM_HEIGHT
    );

    int newWidth = CAM_WIDTH * scale;
    int newHeight = CAM_HEIGHT * scale;

    int offsetX = (AI_WIDTH - newWidth) / 2;
    int offsetY = (AI_HEIGHT - newHeight) / 2;

    for (int y = 0; y < newHeight; y++) {

        int srcY =
            y * CAM_HEIGHT / newHeight;

        uint8_t* srcRow =
            rgbBuffer + srcY * CAM_WIDTH * 3;

        uint8_t* dstRow =
            aiBuffer +
            ((y + offsetY) * AI_WIDTH +
             offsetX) * 3;

        for (int x = 0; x < newWidth; x++) {

            int srcX =
                x * CAM_WIDTH / newWidth;

            int src = srcX * 3;
            int dst = x * 3;

            dstRow[dst] =
                srcRow[src];

            dstRow[dst + 1] =
                srcRow[src + 1];

            dstRow[dst + 2] =
                srcRow[src + 2];
        }
    }
}

// ==========================================
// EDGE IMPULSE SIGNAL
// ==========================================

static int getSignalData(
    size_t offset,
    size_t length,
    float* out_ptr
) {

    size_t pixel = offset * 3;

    for (size_t i = 0; i < length; i++) {

        uint32_t r = aiBuffer[pixel];
        uint32_t g = aiBuffer[pixel + 1];
        uint32_t b = aiBuffer[pixel + 2];

        out_ptr[i] = (float)(
            (r << 16) |
            (g << 8) |
            b
        );

        pixel += 3;
    }

    return 0;
}

// ==========================================
// SOFTWARE LOCK TIMER
// ==========================================

void updateLockUnsafe() {

    if (
        aiState.unlocked &&
        millis() - aiState.unlockStarted
            >= UNLOCK_TIME
    ) {

        aiState.unlocked = false;

        Serial.println("[LOCK] Locked");
    }

    // Clear outdated AI results

    if (
        aiState.ready &&
        millis() - aiState.lastResult > 3000
    ) {

        aiState.ready = false;
        aiState.detected = false;
        aiState.unlocked = false;

        aiState.confidence = 0;
        aiState.boxCount = 0;
        aiState.consecutiveFrames = 0;
        aiState.missingFrames = 0;
        aiState.fps = 0;
    }
}

// ==========================================
// AI ERROR HANDLER
// ==========================================

void setAIError() {

    xSemaphoreTake(
        stateMutex,
        portMAX_DELAY
    );

    aiState.ready = false;
    aiState.detected = false;
    aiState.unlocked = false;

    aiState.confidence = 0;
    aiState.consecutiveFrames = 0;
    aiState.missingFrames = 0;
    aiState.boxCount = 0;
    aiState.fps = 0;

    xSemaphoreGive(stateMutex);
}

// ==========================================
// AI TASK - CORE 1
// ==========================================

void aiTask(void* parameter) {

    uint32_t lastFrameID = 0;

    uint32_t aiFrames = 0;
    uint32_t lastFPSUpdate = millis();

    Serial.printf(
        "[AI] Running on core %d\n",
        xPortGetCoreID()
    );

    while (true) {

        size_t localLength = 0;

        if (
            xSemaphoreTake(
                frameMutex,
                pdMS_TO_TICKS(50)
            ) == pdTRUE
        ) {

            if (
                frameID != lastFrameID &&
                jpegLength > 0
            ) {

                localLength = jpegLength;

                memcpy(
                    aiJpegBuffer,
                    jpegBuffer,
                    localLength
                );

                lastFrameID = frameID;
            }

            xSemaphoreGive(frameMutex);
        }

        if (localLength == 0) {

            vTaskDelay(pdMS_TO_TICKS(10));

            continue;
        }

        uint32_t started = millis();

        bool converted = fmt2rgb888(
            aiJpegBuffer,
            localLength,
            PIXFORMAT_JPEG,
            rgbBuffer
        );

        if (!converted) {

            Serial.println("[AI] RGB error");

            setAIError();

            vTaskDelay(pdMS_TO_TICKS(50));

            continue;
        }

        resizeForAI();

        signal_t signal;

        signal.total_length =
            AI_WIDTH * AI_HEIGHT;

        signal.get_data = &getSignalData;

        ei_impulse_result_t result = {};

        EI_IMPULSE_ERROR err =
            run_classifier(
                &signal,
                &result,
                false
            );

        uint32_t inferenceMs =
            millis() - started;

        if (err != EI_IMPULSE_OK) {

            Serial.printf(
                "[AI] Error: %d\n",
                err
            );

            setAIError();

            vTaskDelay(pdMS_TO_TICKS(100));

            continue;
        }

        float bestConfidence = 0;

        DetectionBox localBoxes[MAX_BOXES];

        int localBoxCount = 0;

        // Convert model coordinates
        // to original camera coordinates.

        float scale = min(
            (float)AI_WIDTH / CAM_WIDTH,
            (float)AI_HEIGHT / CAM_HEIGHT
        );

        int resizedWidth = CAM_WIDTH * scale;
        int resizedHeight = CAM_HEIGHT * scale;

        int padX =
            (AI_WIDTH - resizedWidth) / 2;

        int padY =
            (AI_HEIGHT - resizedHeight) / 2;

        for (
            size_t i = 0;
            i < result.bounding_boxes_count;
            i++
        ) {

            auto box = result.bounding_boxes[i];

            if (box.value <= 0.0f) {
                continue;
            }

            if (
                strcmp(
                    box.label,
                    "thumbs_up"
                ) != 0
            ) {

                continue;
            }

            int x1 = constrain(
                (int)(((float)box.x - padX)
                    / scale),
                0,
                CAM_WIDTH
            );

            int y1 = constrain(
                (int)(((float)box.y - padY)
                    / scale),
                0,
                CAM_HEIGHT
            );

            int x2 = constrain(
                (int)(((float)box.x +
                    box.width - padX) / scale),
                0,
                CAM_WIDTH
            );

            int y2 = constrain(
                (int)(((float)box.y +
                    box.height - padY) / scale),
                0,
                CAM_HEIGHT
            );

            if (x2 <= x1 || y2 <= y1) {
                continue;
            }

            if (box.value > bestConfidence) {

                bestConfidence = box.value;
            }

            if (
                box.value >= AI_THRESHOLD &&
                localBoxCount < MAX_BOXES
            ) {

                DetectionBox& b =
                    localBoxes[localBoxCount++];

                b.x = x1;
                b.y = y1;
                b.width = x2 - x1;
                b.height = y2 - y1;

                b.confidence = box.value;
            }
        }

        // Publish AI results

        xSemaphoreTake(
            stateMutex,
            portMAX_DELAY
        );

        updateLockUnsafe();

        aiState.ready = true;
        aiState.lastResult = millis();

        aiState.confidence =
            bestConfidence;

        aiState.inferenceMs =
            inferenceMs;

        aiState.detected =
            bestConfidence >= AI_THRESHOLD;

        aiState.boxCount =
            localBoxCount;

        memcpy(
            aiState.boxes,
            localBoxes,
            localBoxCount *
            sizeof(DetectionBox)
        );

        // Gesture confirmation

        if (aiState.detected) {

            aiState.missingFrames = 0;

            if (
                aiState.consecutiveFrames <
                REQUIRED_FRAMES
            ) {

                aiState.consecutiveFrames++;
            }

            if (
                aiState.consecutiveFrames
                    >= REQUIRED_FRAMES &&
                aiState.armed &&
                !aiState.unlocked
            ) {

                aiState.unlocked = true;

                aiState.unlockStarted =
                    millis();

                aiState.armed = false;

                Serial.println(
                    "[LOCK] Unlocked for 15s"
                );
            }

        } else {

            aiState.consecutiveFrames = 0;

            if (bestConfidence < 0.50f) {

                if (aiState.missingFrames < 3) {

                    aiState.missingFrames++;
                }

                if (aiState.missingFrames >= 3) {

                    aiState.armed = true;
                }

            } else {

                aiState.missingFrames = 0;
            }
        }

        aiFrames++;

        uint32_t elapsed =
            millis() - lastFPSUpdate;

        if (elapsed >= 1000) {

            aiState.fps =
                aiFrames * 1000.0f / elapsed;

            aiFrames = 0;

            lastFPSUpdate = millis();
        }

        xSemaphoreGive(stateMutex);

        Serial.printf(
            "[AI] %.1f%% | %lu ms | Boxes: %d\n",
            bestConfidence * 100.0f,
            (unsigned long)inferenceMs,
            localBoxCount
        );

        vTaskDelay(pdMS_TO_TICKS(AI_DELAY));
    }
}

// ==========================================
// MJPEG STREAM
// ==========================================

#define STREAM_BOUNDARY "gestureai_frame"

static const char* STREAM_TYPE =
    "multipart/x-mixed-replace; boundary="
    STREAM_BOUNDARY;

static const char* STREAM_SEPARATOR =
    "\r\n--" STREAM_BOUNDARY "\r\n";

static const char* STREAM_HEADER =
    "Content-Type: image/jpeg\r\n"
    "Content-Length: %u\r\n\r\n";

static esp_err_t streamHandler(
    httpd_req_t* req
) {

    if (!cameraReady) {

        httpd_resp_send_err(
            req,
            HTTPD_500_INTERNAL_SERVER_ERROR,
            "Camera unavailable"
        );

        return ESP_FAIL;
    }

    uint8_t* streamBuffer =
        (uint8_t*)ps_malloc(MAX_JPEG_SIZE);

    if (!streamBuffer) {

        httpd_resp_send_err(
            req,
            HTTPD_500_INTERNAL_SERVER_ERROR,
            "Memory allocation failed"
        );

        return ESP_FAIL;
    }

    httpd_resp_set_type(
        req,
        STREAM_TYPE
    );

    httpd_resp_set_hdr(
        req,
        "Cache-Control",
        "no-store"
    );

    uint32_t lastFrameID = 0;

    esp_err_t res = ESP_OK;

    char header[100];

    while (res == ESP_OK) {

        size_t length = 0;

        if (
            xSemaphoreTake(
                frameMutex,
                pdMS_TO_TICKS(50)
            ) == pdTRUE
        ) {

            if (
                frameID != lastFrameID &&
                jpegLength > 0
            ) {

                length = jpegLength;

                memcpy(
                    streamBuffer,
                    jpegBuffer,
                    length
                );

                lastFrameID = frameID;
            }

            xSemaphoreGive(frameMutex);
        }

        if (length == 0) {

            vTaskDelay(1);

            continue;
        }

        res = httpd_resp_send_chunk(
            req,
            STREAM_SEPARATOR,
            strlen(STREAM_SEPARATOR)
        );

        if (res != ESP_OK) {
            break;
        }

        int headerLength = snprintf(
            header,
            sizeof(header),
            STREAM_HEADER,
            (unsigned int)length
        );

        res = httpd_resp_send_chunk(
            req,
            header,
            headerLength
        );

        if (res != ESP_OK) {
            break;
        }

        res = httpd_resp_send_chunk(
            req,
            (const char*)streamBuffer,
            length
        );

        vTaskDelay(
            pdMS_TO_TICKS(STREAM_DELAY)
        );
    }

    free(streamBuffer);

    return res;
}

// ==========================================
// STATUS API
// ==========================================

static esp_err_t statusHandler(
    httpd_req_t* req
) {

    AIState snapshot;

    xSemaphoreTake(
        stateMutex,
        portMAX_DELAY
    );

    updateLockUnsafe();

    snapshot = aiState;

    xSemaphoreGive(stateMutex);

    float currentCameraFPS;

    xSemaphoreTake(
        frameMutex,
        portMAX_DELAY
    );

    currentCameraFPS = cameraFPS;

    xSemaphoreGive(frameMutex);

    uint32_t remaining = 0;

    if (snapshot.unlocked) {

        uint32_t elapsed =
            millis() - snapshot.unlockStarted;

        if (elapsed < UNLOCK_TIME) {

            remaining =
                (UNLOCK_TIME - elapsed + 999)
                / 1000;
        }
    }

    String json;

    json.reserve(1800);

    json = "{";

    json += "\"ready\":";
    json += snapshot.ready ? "true" : "false";

    json += ",\"detected\":";
    json += snapshot.detected ? "true" : "false";

    json += ",\"unlocked\":";
    json += snapshot.unlocked ? "true" : "false";

    json += ",\"confidence\":";
    json += String(
        snapshot.confidence * 100.0f,
        1
    );

    json += ",\"threshold\":";
    json += String(AI_THRESHOLD * 100.0f, 1);

    json += ",\"inference\":";
    json += String(snapshot.inferenceMs);

    json += ",\"cameraFps\":";
    json += String(currentCameraFPS, 1);

    json += ",\"aiFps\":";
    json += String(snapshot.fps, 1);

    json += ",\"frames\":";
    json += String(snapshot.consecutiveFrames);

    json += ",\"requiredFrames\":";
    json += String(REQUIRED_FRAMES);

    json += ",\"remaining\":";
    json += String(remaining);

    json += ",\"psram\":";
    json += String(ESP.getFreePsram());

    json += ",\"heap\":";
    json += String(ESP.getFreeHeap());

    json += ",\"boxes\":[";

    for (int i = 0; i < snapshot.boxCount; i++) {

        if (i > 0) {
            json += ",";
        }

        DetectionBox b = snapshot.boxes[i];

        json += "{";

        json += "\"x\":";
        json += String(b.x);

        json += ",\"y\":";
        json += String(b.y);

        json += ",\"w\":";
        json += String(b.width);

        json += ",\"h\":";
        json += String(b.height);

        json += ",\"confidence\":";
        json += String(
            b.confidence * 100.0f,
            1
        );

        json += "}";
    }

    json += "]}";

    httpd_resp_set_type(
        req,
        "application/json"
    );

    httpd_resp_set_hdr(
        req,
        "Cache-Control",
        "no-store"
    );

    return httpd_resp_send(
        req,
        json.c_str(),
        json.length()
    );
}

// ==========================================
// WEB INTERFACE
// ==========================================

const char PAGE[] PROGMEM = R"HTML(
<!DOCTYPE html>
<html lang="pl">
<head>

<meta charset="UTF-8">

<meta name="viewport"
      content="width=device-width, initial-scale=1">

<title>GestureAI LIVE V1.3</title>

<style>

* {
    box-sizing: border-box;
}

body {
    background: #0f172a;
    color: #f8fafc;
    font-family: Arial, sans-serif;
    margin: 0;
    padding: 18px;
}

.container {
    max-width: 900px;
    margin: auto;
}

.header {
    display: flex;
    align-items: center;
    justify-content: space-between;
    margin-bottom: 20px;
}

h1 {
    font-size: 26px;
    margin: 0;
}

.subtitle {
    color: #94a3b8;
    font-size: 12px;
    margin-top: 6px;
}

.online {
    background: #14532d;
    color: #4ade80;
    padding: 9px 13px;
    border-radius: 20px;
    font-size: 12px;
}

.panel {
    background: #1e293b;
    border: 1px solid #334155;
    border-radius: 15px;
    padding: 15px;
    margin-bottom: 15px;
}

.camera-container {
    position: relative;
    aspect-ratio: 4 / 3;
    overflow: hidden;
    border-radius: 10px;
    background: black;
}

#camera {
    width: 100%;
    height: 100%;
    display: block;
}

#overlay {
    position: absolute;
    inset: 0;
    width: 100%;
    height: 100%;
    pointer-events: none;
}

.live {
    position: absolute;
    top: 10px;
    left: 10px;
    background: #dc2626;
    padding: 6px 12px;
    border-radius: 5px;
    font-size: 12px;
    font-weight: bold;
}

.tracking {
    position: absolute;
    top: 10px;
    right: 10px;
    background: rgba(0,0,0,0.7);
    color: #00ff44;
    padding: 6px 10px;
    border-radius: 5px;
    font-size: 11px;
    font-weight: bold;
}

.status {
    text-align: center;
    padding: 24px;
}

.locked {
    background: #450a0a;
    border-color: #991b1b;
    color: #f87171;
}

.unlocked {
    background: #052e16;
    border-color: #15803d;
    color: #4ade80;
}

.lock-icon {
    font-size: 45px;
}

.status-title {
    font-size: 26px;
    font-weight: bold;
    margin-top: 10px;
}

.description {
    color: #cbd5e1;
    font-size: 14px;
}

.timer {
    font-size: 32px;
    font-weight: bold;
}

.grid {
    display: grid;
    grid-template-columns: repeat(2, 1fr);
    gap: 12px;
}

.metric {
    background: #1e293b;
    border: 1px solid #334155;
    border-radius: 12px;
    padding: 16px;
}

.label {
    color: #94a3b8;
    font-size: 12px;
    margin-bottom: 8px;
}

.value {
    font-size: 24px;
    font-weight: bold;
}

.gesture {
    font-size: 18px;
    font-weight: bold;
    text-align: center;
}

.progress {
    height: 8px;
    background: #334155;
    border-radius: 10px;
    overflow: hidden;
    margin-top: 15px;
}

.progress-fill {
    height: 100%;
    width: 0%;
    background: #22c55e;
    transition: width 0.15s;
}

.settings {
    display: flex;
    align-items: center;
    justify-content: space-between;
    gap: 15px;
    margin-bottom: 12px;
}

input[type=range] {
    width: 100%;
    accent-color: #22c55e;
}

.footer {
    color: #64748b;
    text-align: center;
    font-size: 12px;
    padding: 22px;
}

</style>
</head>

<body>

<div class="container">

    <div class="header">

        <div>
            <h1>GestureAI LIVE</h1>
            <div class="subtitle">
                V1.3 - Green Box Edition
            </div>
        </div>

        <div class="online" id="connection">
            CONNECTING
        </div>

    </div>

    <div class="panel">

        <div class="camera-container">

            <img id="camera" alt="Kamera OV5640">

            <canvas
                id="overlay"
                width="320"
                height="240">
            </canvas>

            <div class="live" id="liveBadge">
                MJPEG LIVE
            </div>

            <div class="tracking" id="tracking">
                SEARCHING
            </div>

        </div>

    </div>

    <div class="panel">

        <div class="gesture" id="gesture">
            Oczekiwanie na gest...
        </div>

        <div class="progress">

            <div class="progress-fill"
                 id="confidenceBar">
            </div>

        </div>

    </div>

    <div class="panel status locked"
         id="statusPanel">

        <div class="lock-icon" id="lockIcon">
            🔒
        </div>

        <div class="status-title" id="lockStatus">
            ZABLOKOWANO
        </div>

        <p class="description" id="description">
            Pokaż kciuk w górę
        </p>

        <div class="timer" id="timer"></div>

    </div>

    <div class="panel">

        <div class="settings">

            <span>Rozmiar zielonej ramki</span>

            <strong id="boxScaleValue">
                2.5x
            </strong>

        </div>

        <input
            type="range"
            id="boxScale"
            min="1"
            max="5"
            step="0.1"
            value="2.5">

    </div>

    <div class="grid">

        <div class="metric">
            <div class="label">Kamera FPS</div>
            <div class="value" id="cameraFps">--</div>
        </div>

        <div class="metric">
            <div class="label">AI FPS</div>
            <div class="value" id="aiFps">--</div>
        </div>

        <div class="metric">
            <div class="label">Pewność AI</div>
            <div class="value" id="confidence">--</div>
        </div>

        <div class="metric">
            <div class="label">Czas przetwarzania</div>
            <div class="value" id="inference">--</div>
        </div>

        <div class="metric">
            <div class="label">Potwierdzenie gestu</div>
            <div class="value" id="frames">0 / 3</div>
        </div>

        <div class="metric">
            <div class="label">Wykryte obiekty</div>
            <div class="value" id="boxCount">0</div>
        </div>

        <div class="metric">
            <div class="label">Wolna PSRAM</div>
            <div class="value" id="psram">--</div>
        </div>

        <div class="metric">
            <div class="label">Wolny HEAP</div>
            <div class="value" id="heap">--</div>
        </div>

        <div class="metric">
            <div class="label">Procesor</div>
            <div class="value">Dual Core</div>
        </div>

        <div class="metric">
            <div class="label">Model AI</div>
            <div class="value">FOMO INT8</div>
        </div>

        <div class="metric">
            <div class="label">Streaming</div>
            <div class="value">MJPEG</div>
        </div>

        <div class="metric">
            <div class="label">Próg detekcji</div>
            <div class="value" id="threshold">85%</div>
        </div>

    </div>

    <div class="footer">
        GestureAI LIVE V1.3 |
        ESP32-S3 | OV5640 |
        FreeRTOS | Green Box
    </div>

</div>

<script>

const $ = id => document.getElementById(id);

const camera = $("camera");
const canvas = $("overlay");

const ctx = canvas.getContext("2d");

let boxScale = 2.5;
let threshold = 85;
let currentBoxes = [];
let lastStatus = 0;

// ==========================================
// STREAM CONNECTION
// ==========================================

function startStream() {

    camera.src =
        "http://" +
        location.hostname +
        ":81/stream?t=" +
        Date.now();
}

camera.onerror = function() {

    $("liveBadge").textContent = "OFFLINE";

    currentBoxes = [];

    ctx.clearRect(0, 0, 320, 240);

    setTimeout(startStream, 1500);
};

camera.onload = function() {

    $("liveBadge").textContent = "MJPEG LIVE";
};

// ==========================================
// GREEN BOX SIZE CONTROL
// ==========================================

$("boxScale").addEventListener(
    "input",
    function() {

        boxScale = Number(this.value);

        $("boxScaleValue").textContent =
            boxScale.toFixed(1) + "x";

        drawBoxes(currentBoxes);
    }
);

// ==========================================
// GREEN DETECTION BOXES
// ==========================================

function drawBoxes(boxes) {

    ctx.clearRect(
        0,
        0,
        canvas.width,
        canvas.height
    );

    for (const b of boxes) {

        if (b.confidence < threshold) {
            continue;
        }

        const centerX = b.x + b.w / 2;
        const centerY = b.y + b.h / 2;

        // Enlarge the original FOMO box

        const size = Math.min(
            240,
            Math.max(b.w, b.h) * boxScale + 30
        );

        const x = Math.max(
            0,
            Math.min(
                centerX - size / 2,
                320 - size
            )
        );

        const y = Math.max(
            0,
            Math.min(
                centerY - size / 2,
                240 - size
            )
        );

        // Green square

        ctx.strokeStyle = "#00ff44";
        ctx.lineWidth = 2;

        ctx.strokeRect(
            x,
            y,
            size,
            size
        );

        // Highlighted corners

        const corner = Math.min(
            14,
            size / 3
        );

        ctx.lineWidth = 3.5;

        ctx.beginPath();

        // Top left

        ctx.moveTo(x, y + corner);
        ctx.lineTo(x, y);
        ctx.lineTo(x + corner, y);

        // Top right

        ctx.moveTo(x + size - corner, y);
        ctx.lineTo(x + size, y);
        ctx.lineTo(x + size, y + corner);

        // Bottom left

        ctx.moveTo(x, y + size - corner);
        ctx.lineTo(x, y + size);
        ctx.lineTo(x + corner, y + size);

        // Bottom right

        ctx.moveTo(
            x + size - corner,
            y + size
        );

        ctx.lineTo(
            x + size,
            y + size
        );

        ctx.lineTo(
            x + size,
            y + size - corner
        );

        ctx.stroke();

        // Detection center

        ctx.fillStyle = "#00ff44";

        ctx.beginPath();

        ctx.arc(
            centerX,
            centerY,
            3,
            0,
            Math.PI * 2
        );

        ctx.fill();

        // Detection label

        const label =
            "thumbs_up " +
            b.confidence.toFixed(1) +
            "%";

        ctx.font = "bold 11px Arial";

        const textWidth =
            ctx.measureText(label).width + 10;

        const labelX = Math.max(
            0,
            Math.min(x, 320 - textWidth)
        );

        const labelY = Math.max(
            0,
            y - 18
        );

        ctx.fillStyle = "#00ff44";

        ctx.fillRect(
            labelX,
            labelY,
            textWidth,
            18
        );

        ctx.fillStyle = "#000000";

        ctx.fillText(
            label,
            labelX + 5,
            labelY + 13
        );
    }
}

// ==========================================
// UPDATE STATUS
// ==========================================

async function updateStatus() {

    const controller = new AbortController();

    const timeout = setTimeout(
        () => controller.abort(),
        3000
    );

    try {

        const response = await fetch(
            "/status",
            {
                cache: "no-store",
                signal: controller.signal
            }
        );

        if (!response.ok) {

            throw new Error("HTTP error");
        }

        const d = await response.json();

        lastStatus = Date.now();

        threshold = d.threshold;

        $("connection").textContent =
            d.ready ? "AI ONLINE" : "AI WAITING";

        $("connection").style.color =
            d.ready ? "#4ade80" : "#facc15";

        $("cameraFps").textContent =
            d.cameraFps.toFixed(1);

        $("aiFps").textContent =
            d.aiFps.toFixed(1);

        $("confidence").textContent =
            d.confidence.toFixed(1) + "%";

        $("confidenceBar").style.width =
            d.confidence + "%";

        $("inference").textContent =
            d.inference + " ms";

        $("frames").textContent =
            d.frames + " / " + d.requiredFrames;

        $("threshold").textContent =
            d.threshold.toFixed(0) + "%";

        $("psram").textContent =
            (d.psram / 1048576).toFixed(2)
            + " MB";

        $("heap").textContent =
            (d.heap / 1024).toFixed(0)
            + " KB";

        currentBoxes = d.ready ? d.boxes : [];

        $("boxCount").textContent =
            currentBoxes.length;

        if (d.detected && d.ready) {

            $("gesture").textContent =
                "👍 WYKRYTO KCIUK W GÓRĘ";

            $("gesture").style.color =
                "#4ade80";

            $("tracking").textContent =
                "GESTURE DETECTED";

            $("tracking").style.color =
                "#00ff44";

        } else {

            $("gesture").textContent =
                "Oczekiwanie na gest...";

            $("gesture").style.color =
                "#94a3b8";

            $("tracking").textContent =
                "SEARCHING";

            $("tracking").style.color =
                "#94a3b8";
        }

        if (d.unlocked) {

            $("statusPanel").className =
                "panel status unlocked";

            $("lockIcon").textContent = "🔓";

            $("lockStatus").textContent =
                "ODBLOKOWANO";

            $("description").textContent =
                "Wykryto prawidłowy gest";

            $("timer").textContent =
                d.remaining + " s";

        } else {

            $("statusPanel").className =
                "panel status locked";

            $("lockIcon").textContent = "🔒";

            $("lockStatus").textContent =
                "ZABLOKOWANO";

            $("description").textContent =
                d.ready
                ? "Pokaż kciuk w górę"
                : "Oczekiwanie na AI";

            $("timer").textContent = "";
        }

        drawBoxes(currentBoxes);

    } catch (error) {

        $("connection").textContent =
            "OFFLINE";

        $("connection").style.color =
            "#f87171";

        $("statusPanel").className =
            "panel status locked";

        $("lockIcon").textContent = "⚠";

        $("lockStatus").textContent =
            "BRAK POŁĄCZENIA";

        $("description").textContent =
            "Stan szafki nieznany";

        $("timer").textContent = "";

        $("gesture").textContent =
            "AI niedostępne";

        $("tracking").textContent =
            "OFFLINE";

        $("boxCount").textContent = "0";

        currentBoxes = [];

        ctx.clearRect(0, 0, 320, 240);

    } finally {

        clearTimeout(timeout);
    }

    setTimeout(updateStatus, 150);
}

// Remove stale detection boxes

setInterval(function() {

    if (Date.now() - lastStatus > 3000) {

        currentBoxes = [];

        ctx.clearRect(0, 0, 320, 240);
    }

}, 500);

startStream();
updateStatus();

</script>

</body>
</html>
)HTML";

// ==========================================
// ROOT HTTP HANDLER
// ==========================================

static esp_err_t rootHandler(
    httpd_req_t* req
) {

    httpd_resp_set_type(
        req,
        "text/html; charset=utf-8"
    );

    httpd_resp_set_hdr(
        req,
        "Cache-Control",
        "no-store"
    );

    return httpd_resp_send(
        req,
        PAGE,
        HTTPD_RESP_USE_STRLEN
    );
}

// ==========================================
// HTTP SERVERS
// ==========================================

bool startServers() {

    httpd_config_t config =
        HTTPD_DEFAULT_CONFIG();

    config.server_port = 80;
    config.ctrl_port = 32768;

    config.core_id = 0;
    config.stack_size = 8192;

    config.max_uri_handlers = 8;
    config.lru_purge_enable = true;

    if (
        httpd_start(
            &webServer,
            &config
        ) != ESP_OK
    ) {

        Serial.println("[HTTP] Start failed");

        return false;
    }

    httpd_uri_t rootURI = {};

    rootURI.uri = "/";
    rootURI.method = HTTP_GET;
    rootURI.handler = rootHandler;

    httpd_register_uri_handler(
        webServer,
        &rootURI
    );

    httpd_uri_t statusURI = {};

    statusURI.uri = "/status";
    statusURI.method = HTTP_GET;
    statusURI.handler = statusHandler;

    httpd_register_uri_handler(
        webServer,
        &statusURI
    );

    // Independent MJPEG server

    httpd_config_t streamConfig =
        HTTPD_DEFAULT_CONFIG();

    streamConfig.server_port = 81;
    streamConfig.ctrl_port = 32769;

    streamConfig.core_id = 0;
    streamConfig.stack_size = 8192;

    streamConfig.send_wait_timeout = 5;

    if (
        httpd_start(
            &streamServer,
            &streamConfig
        ) != ESP_OK
    ) {

        Serial.println("[STREAM] Start failed");

        return false;
    }

    httpd_uri_t streamURI = {};

    streamURI.uri = "/stream";
    streamURI.method = HTTP_GET;
    streamURI.handler = streamHandler;

    httpd_register_uri_handler(
        streamServer,
        &streamURI
    );

    Serial.println("[HTTP] Port 80 ready");
    Serial.println("[STREAM] Port 81 ready");

    return true;
}

// ==========================================
// WIFI INITIALIZATION
// ==========================================

bool initWiFi() {

    WiFi.mode(WIFI_AP);

    WiFi.setSleep(false);

    IPAddress ip(192, 168, 4, 1);
    IPAddress gateway(192, 168, 4, 1);
    IPAddress subnet(255, 255, 255, 0);

    if (
        !WiFi.softAPConfig(
            ip,
            gateway,
            subnet
        )
    ) {

        return false;
    }

    if (
        !WiFi.softAP(
            ssid,
            password,
            6,
            false,
            2
        )
    ) {

        return false;
    }

    Serial.println("[WIFI] Access Point ready");

    Serial.print("[WIFI] IP: ");
    Serial.println(WiFi.softAPIP());

    return true;
}

// ==========================================
// SETUP
// ==========================================

void setup() {

    Serial.begin(115200);

    delay(1500);

    Serial.println();
    Serial.println("==========================");
    Serial.println("GestureAI LIVE V1.3");
    Serial.println("GREEN BOX EDITION");
    Serial.println("==========================");

    Serial.printf(
        "CPU: %u MHz\n",
        ESP.getCpuFreqMHz()
    );

    Serial.printf(
        "PSRAM: %u bytes\n",
        ESP.getPsramSize()
    );

    Serial.printf(
        "AI input: %d x %d\n",
        AI_WIDTH,
        AI_HEIGHT
    );

    aiState.armed = true;

    if (!initMemory()) {

        Serial.println("[ERROR] Memory");

        return;
    }

    cameraReady = initCamera();

    if (!cameraReady) {

        Serial.println("[ERROR] Camera");

        return;
    }

    if (!initWiFi()) {

        Serial.println("[ERROR] WiFi");

        return;
    }

    // Camera capture - CORE 0

    BaseType_t camResult =
        xTaskCreatePinnedToCore(
            cameraTask,
            "CameraTask",
            8192,
            nullptr,
            2,
            nullptr,
            0
        );

    // AI inference - CORE 1

    BaseType_t aiResult =
        xTaskCreatePinnedToCore(
            aiTask,
            "GestureAI",
            32768,
            nullptr,
            1,
            nullptr,
            1
        );

    if (
        camResult != pdPASS ||
        aiResult != pdPASS
    ) {

        Serial.println("[ERROR] FreeRTOS tasks");

        return;
    }

    if (!startServers()) {

        Serial.println("[ERROR] HTTP server");

        return;
    }

    Serial.println("==========================");
    Serial.println("SYSTEM READY");
    Serial.println("http://192.168.4.1");
    Serial.println("==========================");
}

// ==========================================
// MAIN LOOP
// ==========================================

void loop() {

    if (stateMutex != nullptr) {

        if (
            xSemaphoreTake(
                stateMutex,
                pdMS_TO_TICKS(10)
            ) == pdTRUE
        ) {

            updateLockUnsafe();

            xSemaphoreGive(stateMutex);
        }
    }

    vTaskDelay(pdMS_TO_TICKS(50));
}
