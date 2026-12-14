/*
  DZIUPLA VISION - CAM
  Board: Waveshare ESP32-S3-CAM-OV5640 (SKU 33699)
  IP: 192.168.4.13
  GET /capture     -> one JPEG image
  GET /api/status  -> module status
*/
#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Wire.h>
#include "esp_camera.h"

const char *WIFI_SSID = "DZIUPLA-VISION";
const char *WIFI_PASSWORD = "Dziupla2026";

IPAddress CAM_IP(192, 168, 4, 13);
IPAddress GATEWAY(192, 168, 4, 1);
IPAddress SUBNET(255, 255, 255, 0);

WebServer server(80);
bool cameraReady = false;
uint32_t photosTaken = 0;
uint32_t lastHeartbeat = 0;

// Official Waveshare ESP32-S3-CAM-OVxxxx camera pin assignment.
#define PWDN_GPIO_NUM -1
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM 38
#define SIOD_GPIO_NUM 8
#define SIOC_GPIO_NUM 7
#define Y9_GPIO_NUM 21
#define Y8_GPIO_NUM 39
#define Y7_GPIO_NUM 40
#define Y6_GPIO_NUM 42
#define Y5_GPIO_NUM 46
#define Y4_GPIO_NUM 48
#define Y3_GPIO_NUM 47
#define Y2_GPIO_NUM 45
#define VSYNC_GPIO_NUM 17
#define HREF_GPIO_NUM 18
#define PCLK_GPIO_NUM 41

// CH32V003 I/O expander: address 0x24, mode register 0x02,
// output register 0x03. IO6 enables the camera.
bool writeIOExtension(uint8_t reg, uint8_t value)
{
  Wire.beginTransmission(0x24);
  Wire.write(reg);
  Wire.write(value);
  return Wire.endTransmission() == 0;
}

bool initializeIOExtension()
{
  Wire.begin(8, 7, 100000);
  if (!writeIOExtension(0x02, 0xFF))
    return false;
  if (!writeIOExtension(0x03, 0x40))
    return false;
  delay(100);
  return true;
}

bool initializeCamera()
{
  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk = XCLK_GPIO_NUM;
  config.pin_pclk = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;
  config.frame_size = FRAMESIZE_QVGA;
  config.jpeg_quality = 12;
  config.fb_count = 1;
  config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
  config.fb_location = CAMERA_FB_IN_DRAM;

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK)
  {
    Serial.printf("[CAM] Camera init failed: 0x%x\n", err);
    return false;
  }
  sensor_t *sensor = esp_camera_sensor_get();
  if (sensor)
    Serial.printf("[CAM] Sensor PID: 0x%04X\n", sensor->id.PID);
  return true;
}

void addCors()
{
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Access-Control-Allow-Methods", "GET, OPTIONS");
  server.sendHeader("Access-Control-Allow-Headers", "Content-Type");
  server.sendHeader("Cache-Control", "no-store");
}

void handleOptions()
{
  addCors();
  server.send(204);
}

void handleCapture()
{
  if (!cameraReady)
  {
    addCors();
    server.send(503, "application/json", "{\"ok\":false,\"error\":\"camera_not_ready\"}");
    return;
  }

  camera_fb_t *frame = esp_camera_fb_get();
  if (!frame)
  {
    addCors();
    server.send(500, "application/json", "{\"ok\":false,\"error\":\"capture_failed\"}");
    return;
  }

  WiFiClient client = server.client();
  addCors();
  server.setContentLength(frame->len);
  server.send(200, "image/jpeg", "");
  size_t sent = client.write(frame->buf, frame->len);

  if (sent == frame->len)
  {
    photosTaken++;
    Serial.printf("[CAM] Photo %lu sent, %u bytes\n",
                  (unsigned long)photosTaken, (unsigned int)frame->len);
  }
  else
  {
    Serial.printf("[CAM] Partial transfer: %u/%u\n",
                  (unsigned int)sent, (unsigned int)frame->len);
  }
  esp_camera_fb_return(frame);
}

void handleStatus()
{
  String json = "{\"device\":\"CAM\",\"status\":\"online\",\"ip\":\"" +
                WiFi.localIP().toString() + "\",\"camera_ready\":" +
                String(cameraReady ? "true" : "false") + ",\"photos_taken\":" +
                String(photosTaken) + "}";
  addCors();
  server.send(200, "application/json", json);
}

void sendHeartbeat()
{
  if (WiFi.status() != WL_CONNECTED)
    return;
  WiFiClient client;
  if (!client.connect(GATEWAY, 80))
    return;
  const char *request =
      "GET /api/heartbeat?device=CAM&message=CAM%20ready HTTP/1.1\r\n"
      "Host: 192.168.4.1\r\nConnection: close\r\n\r\n";
  client.print(request);
  uint32_t started = millis();
  while (client.connected() && millis() - started < 500)
  {
    while (client.available())
      client.read();
    delay(1);
  }
  client.stop();
  lastHeartbeat = millis();
}

void setup()
{
  Serial.begin(115200);
  delay(1000);
  Serial.println("\n[DZIUPLA] CAM starting");

  if (!initializeIOExtension())
  {
    Serial.println("[CAM] ERROR: CH32V003 IO extension initialization failed");
  }
  else
  {
    Serial.println("[CAM] Camera enable output IO6 set");
  }

  cameraReady = initializeCamera();

  WiFi.persistent(false);
  WiFi.setSleep(false);
  WiFi.mode(WIFI_STA);
  WiFi.config(CAM_IP, GATEWAY, SUBNET, GATEWAY);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  Serial.print("[CAM] Connecting to DZIUPLA-VISION");
  uint32_t started = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - started < 20000)
  {
    delay(300);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED)
  {
    Serial.print("[CAM] IP: ");
    Serial.println(WiFi.localIP());
  }
  else
  {
    Serial.println("[CAM] Wi-Fi connection failed; retrying in loop");
  }

  server.on("/", HTTP_GET, []()
            {
    addCors();
    server.send(200, "text/plain; charset=utf-8",
      "DZIUPLA VISION CAM. Use GET /capture or GET /api/status."); });
  server.on("/capture", HTTP_GET, handleCapture);
  server.on("/capture", HTTP_OPTIONS, handleOptions);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.begin();

  Serial.printf("[CAM] Camera ready: %s\n", cameraReady ? "YES" : "NO");
  Serial.println("[CAM] Capture endpoint: http://192.168.4.13/capture");
  sendHeartbeat();
}

void loop()
{
  server.handleClient();

  if (WiFi.status() != WL_CONNECTED)
  {
    static uint32_t reconnectAt = 0;
    if (millis() - reconnectAt > 5000)
    {
      reconnectAt = millis();
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    }
  }
  else if (millis() - lastHeartbeat > 5000)
  {
    sendHeartbeat();
  }
  delay(2);
}
