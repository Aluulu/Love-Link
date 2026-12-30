#include <Arduino.h>
#include <WiFi.h>
#include <WebSocketsClient.h>
#include <ArduinoJson.h>
#include <TFT_eSPI.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <esp_system.h>
#include <time.h>
#include <math.h>
#include <string.h>

#include "secrets.h"
#include "root_ca.h"

#if !defined(WIFI_SSID) || !defined(WIFI_PASSWORD) || !defined(DEVICE_ID) || \
    !defined(PARTNER_DEVICE_ID) || !defined(DEVICE_TOKEN)
#error "Missing configuration. Copy include/secrets.example.h to include/secrets.h."
#endif

namespace {
constexpr uint32_t kHeartbeatIntervalMs = 20000;
constexpr uint32_t kWifiRetryIntervalMs = 10000;
constexpr uint32_t kPendingSendRetryMs = 5000;
constexpr uint32_t kMessageAcceptanceTimeoutMs = 5000;
constexpr uint32_t kWifiConnectTimeoutMs = 20000;
constexpr uint32_t kServerConnectTimeoutMs = 20000;
constexpr uint32_t kReadMessageDisplayMs = 10000;
constexpr uint32_t kSentNoticeDisplayMs = 10000;
constexpr uint8_t kMaxStoredMessages = 30;
constexpr char kInboxPath[] = "/inbox.json";
constexpr char kInboxTempPath[] = "/inbox.tmp";

TFT_eSPI tft;
// Render each eye off-screen, then transfer the finished frame in one operation.
// A single reusable sprite keeps RAM use lower than allocating one per eye.
TFT_eSprite eyeSprite = TFT_eSprite(&tft);
bool eyeSpriteReady = false;
WebSocketsClient webSocket;
Preferences preferences;

bool wifiConnected = false;
bool websocketTransportConnected = false;
bool authenticated = false;
bool partnerOnline = false;
bool inboxHasUnread = false;
// Heart eyes are an unread indicator and clear as soon as the local read
// receipt is durably saved.
bool showMessageHearts = false;
bool wifiConnectionFailed = false;
bool serverConnectionFailed = false;
bool sendTaskBusy = false; // True while the durable outbox contains an unsent message.
bool sendFrameAwaitingAcceptance = false;
bool touchWasDown = false;
bool timeSynced = false;
bool websocketStarted = false;

// The interface has an animated home face, a message reader and a message picker.
enum UiMode : uint8_t { UI_HOME, UI_MESSAGE, UI_MENU, UI_STATUS_MENU };
UiMode uiMode = UI_HOME;
enum PartnerActivity : uint8_t {
    ACTIVITY_NONE,
    ACTIVITY_WORK,
    ACTIVITY_UNIVERSITY,
    ACTIVITY_BREAK,
    ACTIVITY_SLEEPING
};
PartnerActivity partnerActivity = ACTIVITY_NONE;
// The device also remembers its own accepted status so its home screen can
// reflect the mode it has shared with its partner.
PartnerActivity ownActivity = ACTIVITY_NONE;
PartnerActivity pendingOwnActivity = ACTIVITY_NONE;
bool ownStatusAwaitingAcceptance = false;

// Dirty flags are intentionally small: routine UI updates never clear the full panel.
enum DirtyRegion : uint8_t {
    DIRTY_NONE = 0,
    DIRTY_STATUS = 1 << 0,
    DIRTY_EYES = 1 << 1,
    DIRTY_FOOTER = 1 << 2,
    DIRTY_ACTIVITY = 1 << 3,
    DIRTY_OWN_STATUS = 1 << 4
};
uint8_t dirtyRegions = DIRTY_STATUS | DIRTY_EYES | DIRTY_FOOTER;
bool fullRedrawNeeded = true;
// Initially show the connection setup composition; it is switched off after
// both Wi-Fi and authenticated WebSocket connectivity are established.
bool lastConnectionSetupLayout = true;

// Eye animation is driven by millis(); there are no blocking animation delays.
int16_t gazeX = 0;
int16_t gazeY = 0;
int16_t gazeTargetX = 0;
int16_t gazeTargetY = 0;
uint32_t nextGazeAt = 0;
uint32_t nextBlinkAt = 0;
uint32_t lastEyeFrameAt = 0;
uint32_t lastSleepZFrameAt = 0;
uint8_t sleepZFrame = 0;
bool blinkActive = false;
uint32_t blinkStartedAt = 0;
uint16_t blinkDurationMs = 170;
enum BlinkStyle : uint8_t { BLINK_BOTH, BLINK_LEFT, BLINK_RIGHT };
enum EyeDisplayMode : uint8_t { EYES_NORMAL, EYES_WIFI, EYES_SERVER };
BlinkStyle blinkStyle = BLINK_BOTH;

enum FaceReaction : uint8_t { FACE_NEUTRAL, FACE_SENDING, FACE_SENT, FACE_RECEIVED };
FaceReaction faceReaction = FACE_NEUTRAL;
uint32_t faceReactionStartedAt = 0;
uint32_t faceReactionUntil = 0;

uint32_t lastHeartbeatAt = 0;
uint32_t lastWifiRetryAt = 0;
uint32_t wifiAttemptStartedAt = 0;
uint32_t serverAttemptStartedAt = 0;
uint32_t lastPendingSendAttemptAt = 0;
uint32_t pendingSendSentAt = 0;
uint32_t ntpRetryAt = 0;
uint32_t readMessageDisplayUntil = 0;
uint32_t sentNoticeDisplayUntil = 0;

String latestMessageId;
String latestMessageSender;
String latestMessageContent = "";
String lastNotice = "Tap anywhere to send a little message";

// RGB565 palette: near-black canvas, soft sclera, blue idle eyes and pink heart eyes.
constexpr uint16_t kBg = 0x0000;
constexpr uint16_t kEyeOutline = 0x092F;
constexpr uint16_t kEyeSclera = 0xEFFF;
constexpr uint16_t kEyeBlue = 0x2DDF;
constexpr uint16_t kEyeBlueLight = 0x6DFF;
constexpr uint16_t kEyePupil = 0x0126;
constexpr uint16_t kEyeGreen = 0x47E0;
constexpr uint16_t kEyeGreenLight = 0x9FF2;
constexpr uint16_t kEyeGreenPupil = 0x0328;
constexpr uint16_t kEyePink = 0xF8B2;
constexpr uint16_t kEyePinkGlow = 0xFC1A;
constexpr uint16_t kEyePinkDark = 0xB8AF;
constexpr uint16_t kEyePinkHeart = 0xFFFF;
constexpr uint16_t kEyeError = 0xF800;
constexpr uint16_t kEyeErrorLight = 0xFBAA;
constexpr uint16_t kStatusConnecting = 0xFD20;
constexpr uint16_t kStatusOn = 0x47E0;
constexpr uint16_t kStatusOff = 0x7800;
constexpr uint16_t kStatusRing = 0x528A;
constexpr uint16_t kMenuBlue = 0x1D7F;
constexpr uint16_t kMenuPink = 0xF1B8;
constexpr uint16_t kMenuPurple = 0xA39F;
constexpr uint16_t kMenuMint = 0x5F76;
constexpr uint16_t kText = 0xFFFF;
constexpr uint16_t kMuted = 0x8410;

// Each device shows the other person's eye colour, so the two companions feel
// like they are sitting beside one another. device_001 is Robyn; device_002 is Ben.
struct EyePalette {
    uint16_t outer;
    uint16_t iris;
    uint16_t pupil;
    uint16_t sparkle;
};

EyePalette companionEyePalette() {
    if (strcmp(DEVICE_ID, "device_001") == 0) {
        // Robyn's device displays Ben's warm brown eyes.
        return {0x7204, 0x9B07, 0x28C1, 0xDD0D};
    }
    if (strcmp(DEVICE_ID, "device_002") == 0) {
        // Ben's device displays Robyn's mostly-green eyes with a blue outer ring.
        return {0x2BFD, 0x3E4E, 0x0205, 0x9FB6};
    }
    return {kEyeOutline, kEyeBlue, kEyePupil, kEyeBlueLight};
}

const char *personNameForDevice(const char *deviceId) {
    if (strcmp(deviceId, "device_001") == 0) return "Robyn";
    if (strcmp(deviceId, "device_002") == 0) return "Ben";
    return "Love Link";
}

const char *localPersonName() {
    return personNameForDevice(DEVICE_ID);
}

const char *partnerPersonName() {
    return personNameForDevice(PARTNER_DEVICE_ID);
}

const char *activityDisplayLabel(PartnerActivity activity) {
    switch (activity) {
        case ACTIVITY_WORK: return "At Work";
        case ACTIVITY_UNIVERSITY: return "At Uni";
        case ACTIVITY_BREAK: return "On a Break";
        case ACTIVITY_SLEEPING: return "Sleeping";
        default: return "Available";
    }
}

void startFaceReaction(FaceReaction reaction, uint32_t durationMs = 0);

String websocketPath() {
    return String("/ws/") + DEVICE_ID;
}

String makeUuid() {
    uint8_t bytes[16];
    esp_fill_random(bytes, sizeof(bytes));
    bytes[6] = (bytes[6] & 0x0F) | 0x40; // UUID version 4
    bytes[8] = (bytes[8] & 0x3F) | 0x80; // RFC 4122 variant

    char value[37];
    snprintf(value, sizeof(value),
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5],
             bytes[6], bytes[7], bytes[8], bytes[9], bytes[10], bytes[11],
             bytes[12], bytes[13], bytes[14], bytes[15]);
    return String(value);
}

void sendWsJson(JsonDocument &doc) {
    if (!websocketTransportConnected) return;
    String frame;
    serializeJson(doc, frame);
    webSocket.sendTXT(frame);
}

bool loadInbox(JsonDocument &doc) {
    doc.clear();
    if (!LittleFS.exists(kInboxPath)) {
        doc["messages"].to<JsonArray>();
        return true;
    }

    File file = LittleFS.open(kInboxPath, "r");
    if (!file) return false;
    DeserializationError error = deserializeJson(doc, file);
    file.close();
    if (error) {
        Serial.printf("Inbox JSON is invalid: %s\n", error.c_str());
        doc.clear();
        doc["messages"].to<JsonArray>();
    }
    if (!doc["messages"].is<JsonArray>()) {
        doc.clear();
        doc["messages"].to<JsonArray>();
    }
    return true;
}

bool saveInbox(JsonDocument &doc) {
    File temp = LittleFS.open(kInboxTempPath, "w");
    if (!temp) return false;
    const size_t written = serializeJson(doc, temp);
    temp.flush();
    temp.close();
    if (written == 0) {
        LittleFS.remove(kInboxTempPath);
        return false;
    }
    LittleFS.remove(kInboxPath);
    if (!LittleFS.rename(kInboxTempPath, kInboxPath)) {
        LittleFS.remove(kInboxTempPath);
        return false;
    }
    return true;
}

bool inboxContains(const String &messageId) {
    JsonDocument doc;
    if (!loadInbox(doc)) return false;
    JsonArray messages = doc["messages"].as<JsonArray>();
    for (JsonObject message : messages) {
        if (message["message_id"].as<String>() == messageId) return true;
    }
    return false;
}

bool persistIncomingMessage(const JsonDocument &event) {
    const String messageId = event["message_id"] | "";
    if (messageId.isEmpty()) return false;

    JsonDocument inbox;
    if (!loadInbox(inbox)) return false;
    JsonArray messages = inbox["messages"].as<JsonArray>();

    for (JsonObject message : messages) {
        if (message["message_id"].as<String>() == messageId) {
            // Already safely stored from an earlier delivery; ACKing again is safe.
            latestMessageId = messageId;
            latestMessageSender = message["sender_id"].as<String>();
            latestMessageContent = message["content"].as<String>();
            inboxHasUnread = !(message["read"] | false);
            showMessageHearts = inboxHasUnread;
            dirtyRegions |= DIRTY_EYES | DIRTY_FOOTER;
            if (inboxHasUnread) startFaceReaction(FACE_RECEIVED, 900);
            return true;
        }
    }

    // Keep a bounded inbox. Only evict messages already marked read. If every
    // slot is unread, refuse to ACK so the server keeps the message queued.
    while (messages.size() >= kMaxStoredMessages) {
        bool removed = false;
        for (size_t index = 0; index < messages.size(); ++index) {
            if (messages[index]["read"] | false) {
                messages.remove(index);
                removed = true;
                break;
            }
        }
        if (!removed) {
            Serial.println("Inbox full of unread messages; leaving this message unacknowledged.");
            lastNotice = "Inbox full - mark a message read";
            dirtyRegions |= DIRTY_FOOTER;
            return false;
        }
    }

    JsonObject stored = messages.add<JsonObject>();
    stored["message_id"] = messageId;
    stored["sender_id"] = event["sender_id"] | "";
    stored["content"] = event["content"] | "";
    stored["sent_at"] = event["sent_at"] | "";
    stored["read"] = false;

    if (!saveInbox(inbox)) {
        Serial.println("Could not persist incoming message; not acknowledging it.");
        lastNotice = "Storage error - message not ACKed";
        dirtyRegions |= DIRTY_FOOTER;
        return false;
    }

    latestMessageId = messageId;
    latestMessageSender = stored["sender_id"].as<String>();
    latestMessageContent = stored["content"].as<String>();
    readMessageDisplayUntil = 0;
    inboxHasUnread = true;
    showMessageHearts = true;
    lastNotice = "New message received";
    dirtyRegions |= DIRTY_EYES | DIRTY_FOOTER;
    if (uiMode == UI_MENU) {
        uiMode = UI_HOME;
        fullRedrawNeeded = true;
    }
    startFaceReaction(FACE_RECEIVED, 900);
    return true;
}

bool markLatestReadLocally() {
    if (latestMessageId.isEmpty()) return false;
    JsonDocument inbox;
    if (!loadInbox(inbox)) return false;
    JsonArray messages = inbox["messages"].as<JsonArray>();
    bool found = false;
    for (JsonObject message : messages) {
        if (message["message_id"].as<String>() == latestMessageId) {
            message["read"] = true;
            found = true;
            break;
        }
    }
    if (!found || !saveInbox(inbox)) return false;
    inboxHasUnread = false;
    showMessageHearts = false;
    dirtyRegions |= DIRTY_EYES | DIRTY_FOOTER;
    return true;
}

void sendAck(const String &messageId) {
    JsonDocument frame;
    frame["type"] = "ack";
    frame["message_id"] = messageId;
    sendWsJson(frame);
}

void sendRead(const String &messageId) {
    // Read state is persisted locally first. Only send the live receipt when
    // the authenticated socket is available; never stall the touch/UI loop
    // with a synchronous HTTPS fallback.
    if (!authenticated) return;
    JsonDocument frame;
    frame["type"] = "read";
    frame["message_id"] = messageId;
    sendWsJson(frame);
}

uint32_t randomBetween(uint32_t minimum, uint32_t maximum) {
    if (maximum <= minimum) return minimum;
    return minimum + (esp_random() % (maximum - minimum + 1));
}

void drawHeart(int x, int y, int size, uint16_t color) {
    const int r = size / 3;
    tft.fillCircle(x - r / 2, y - r / 3, r, color);
    tft.fillCircle(x + r / 2, y - r / 3, r, color);
    tft.fillTriangle(x - size / 2, y, x + size / 2, y, x, y + size / 2, color);
}

String shortText(String value, size_t maxLength) {
    value.replace("\r", " ");
    value.replace("\n", " ");
    // TFT_eSPI's built-in fonts are ASCII-only; render common emoji as text.
    value.replace("\xE2\x9D\xA4", "<3");
    value.replace("\xEF\xB8\x8F", "");
    if (value.length() > maxLength) {
        value = value.substring(0, maxLength - 3) + "...";
    }
    return value;
}

uint16_t wifiIndicatorColor() {
    return wifiConnected ? kStatusOn
        : (wifiConnectionFailed ? kEyeError : kStatusConnecting);
}

uint16_t serverIndicatorColor() {
    return authenticated ? kStatusOn
        : (serverConnectionFailed ? kEyeError
           : (wifiConnected ? kStatusConnecting : kStatusOff));
}

void drawStatusDots() {
    // Tiny top-right dots remain as a quick glance indicator.
    tft.fillRect(404, 4, 72, 34, kBg);
    tft.fillCircle(428, 20, 8, kStatusRing);
    tft.fillCircle(428, 20, 5, wifiIndicatorColor());
    tft.fillCircle(458, 20, 8, kStatusRing);
    tft.fillCircle(458, 20, 5, serverIndicatorColor());
}

void drawDisplayArc(int centerX, int centerY, int radius,
                    float startDegrees, float endDegrees, uint16_t color) {
    const float pi = 3.14159265f;
    int previousX = centerX + static_cast<int>(cosf(startDegrees * pi / 180.0f) * radius);
    int previousY = centerY + static_cast<int>(sinf(startDegrees * pi / 180.0f) * radius);
    for (float angle = startDegrees + 8.0f; angle <= endDegrees + 0.1f; angle += 8.0f) {
        const int x = centerX + static_cast<int>(cosf(angle * pi / 180.0f) * radius);
        const int y = centerY + static_cast<int>(sinf(angle * pi / 180.0f) * radius);
        tft.drawLine(previousX, previousY, x, y, color);
        previousX = x;
        previousY = y;
    }
}

void drawConnectionIndicators() {
    // Keep network symbols outside the eyes, in a compact right-hand column.
    // The top-right dots above remain visible as miniature status lights.
    tft.fillRect(410, 44, 68, 122, kBg);

    const uint16_t wifiColor = wifiIndicatorColor();
    const uint16_t serverColor = serverIndicatorColor();
    const int iconX = 444;

    // Wi-Fi waves.
    drawDisplayArc(iconX, 69, 17, 222.0f, 318.0f, wifiColor);
    drawDisplayArc(iconX, 69, 11, 222.0f, 318.0f, wifiColor);
    drawDisplayArc(iconX, 69, 5, 222.0f, 318.0f, wifiColor);
    tft.fillCircle(iconX, 81, 3, wifiColor);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(wifiColor, kBg);
    tft.drawCentreString("WI-FI", iconX, 91, 1);

    // Three small server bays, using the same colour as the server status dot.
    for (int row = 0; row < 3; ++row) {
        const int y = 111 + row * 10;
        tft.drawRoundRect(iconX - 17, y, 34, 8, 2, serverColor);
        tft.fillCircle(iconX - 11, y + 4, 1, serverColor);
        tft.drawFastHLine(iconX - 5, y + 3, 14, serverColor);
    }
    tft.setTextColor(serverColor, kBg);
    tft.drawCentreString("SERVER", iconX, 146, 1);
    tft.setTextDatum(TL_DATUM);
}

uint8_t blinkOpenPercent(uint32_t now, bool isLeftEye) {
    if (faceReaction == FACE_SENT) {
        const uint32_t elapsed = now - faceReactionStartedAt;
        // A little left-eye wink, followed by a quick happy blink.
        if (elapsed >= 210 && elapsed < 440 && isLeftEye) return 12;
        if (elapsed >= 520 && elapsed < 650) return 12;
    }

    if (!blinkActive) return 100;
    const bool thisEyeBlinks = blinkStyle == BLINK_BOTH ||
        (blinkStyle == BLINK_LEFT && isLeftEye) ||
        (blinkStyle == BLINK_RIGHT && !isLeftEye);
    if (!thisEyeBlinks) return 100;

    const uint32_t elapsed = now - blinkStartedAt;
    const uint32_t half = blinkDurationMs / 2;
    if (elapsed >= blinkDurationMs) return 100;
    if (elapsed < half) {
        return static_cast<uint8_t>(100 - ((elapsed * 88) / (half ? half : 1)));
    }
    return static_cast<uint8_t>(12 + (((elapsed - half) * 88) /
        (blinkDurationMs - half ? blinkDurationMs - half : 1)));
}

void drawSpriteArc(int centerX, int centerY, int radius,
                   float startDegrees, float endDegrees, uint16_t color) {
    const float pi = 3.14159265f;
    int previousX = centerX + static_cast<int>(cosf(startDegrees * pi / 180.0f) * radius);
    int previousY = centerY + static_cast<int>(sinf(startDegrees * pi / 180.0f) * radius);
    for (float angle = startDegrees + 8.0f; angle <= endDegrees + 0.1f; angle += 8.0f) {
        const int x = centerX + static_cast<int>(cosf(angle * pi / 180.0f) * radius);
        const int y = centerY + static_cast<int>(sinf(angle * pi / 180.0f) * radius);
        eyeSprite.drawLine(previousX, previousY, x, y, color);
        previousX = x;
        previousY = y;
    }
}

void drawWifiGlyph(int centerX, int centerY, uint16_t color) {
    // Compact Wi-Fi mark placed over the iris/pupil, so the eye remains visible.
    drawSpriteArc(centerX, centerY + 2, 17, 222.0f, 318.0f, color);
    drawSpriteArc(centerX, centerY + 2, 11, 222.0f, 318.0f, color);
    drawSpriteArc(centerX, centerY + 2, 5, 222.0f, 318.0f, color);
    eyeSprite.fillCircle(centerX, centerY + 12, 3, color);
}

void drawServerGlyph(int centerX, int centerY, uint16_t color) {
    // Three miniature server bays, sized to sit within the eye's iris.
    for (int row = 0; row < 3; ++row) {
        const int y = centerY - 13 + row * 9;
        eyeSprite.fillRoundRect(centerX - 18, y, 36, 7, 2, color);
        eyeSprite.fillCircle(centerX - 12, y + 3, 1, kEyeBlue);
        eyeSprite.drawFastHLine(centerX - 6, y + 2, 16, kEyeBlue);
        eyeSprite.drawFastHLine(centerX - 6, y + 5, 11, kEyeBlue);
    }
}

void drawHeartOnSprite(int centerX, int centerY, int size, uint16_t color) {
    const int radius = max(3, size / 3);
    eyeSprite.fillCircle(centerX - radius / 2, centerY - radius / 3, radius, color);
    eyeSprite.fillCircle(centerX + radius / 2, centerY - radius / 3, radius, color);
    eyeSprite.fillTriangle(centerX - size / 2, centerY,
                            centerX + size / 2, centerY,
                            centerX, centerY + size / 2, color);
}

void drawEye(int centerX, int centerY, int pupilOffsetX, int pupilOffsetY,
             uint8_t openPercent, EyeDisplayMode mode, bool failed, bool pink) {
    constexpr int eyeWidth = 146;
    constexpr int eyeHeight = 174;
    const int spriteX = centerX - eyeWidth / 2 - 8;
    const int spriteY = centerY - eyeHeight / 2 - 5 - 14;
    const int localCenterX = centerX - spriteX;
    const int localCenterY = centerY - spriteY;

    if (!eyeSpriteReady) return;

    eyeSprite.fillSprite(kBg);

    int aperture = (eyeHeight * openPercent) / 100;
    if (aperture < 10) aperture = 10;
    const int eyeTop = localCenterY - aperture / 2 - 5;
    const int outerRadius = min(68, (aperture + 8) / 2);
    const int innerRadius = min(64, aperture / 2);
    const EyePalette palette = companionEyePalette();
    const uint16_t outline = failed ? kEyeError : kEyeOutline;
    const uint16_t sclera = failed ? 0xF7DE : kEyeSclera;
    const uint16_t irisColor = failed ? kEyeError : palette.iris;
    const uint16_t pupilColor = failed ? 0x5800 : palette.pupil;
    const uint16_t irisOuter = failed ? kEyeError : palette.outer;
    const uint16_t sparkle = failed ? kEyeErrorLight : palette.sparkle;
    const uint16_t iconColor = TFT_WHITE;

    eyeSprite.fillRoundRect(localCenterX - eyeWidth / 2 - 4, eyeTop - 4,
                            eyeWidth + 8, aperture + 8, outerRadius, outline);
    eyeSprite.fillRoundRect(localCenterX - eyeWidth / 2, eyeTop,
                            eyeWidth, aperture, innerRadius, sclera);
    eyeSprite.drawRoundRect(localCenterX - eyeWidth / 2, eyeTop,
                            eyeWidth, aperture, innerRadius, failed ? kEyeErrorLight : 0xBDF7);

    if (openPercent < 28 || aperture < 44) {
        const int lidY = localCenterY - 5;
        eyeSprite.fillRoundRect(localCenterX - 47, lidY - 3, 94, 7, 3,
                                failed ? kEyeError : (pink ? kEyePink : kEyeBlue));
        eyeSprite.pushSprite(spriteX, spriteY);
        return;
    }

    const int irisX = localCenterX + constrain(pupilOffsetX, -24, 24);
    const int irisY = localCenterY + 8 + constrain(pupilOffsetY, -14, 16);

    if (pink && mode == EYES_NORMAL) {
        // Layered pink ellipses create a soft, luminous heart-eyed reaction.
        eyeSprite.fillEllipse(irisX, irisY, 48, min(62, aperture / 2 - 3), kEyePinkGlow);
        eyeSprite.fillEllipse(irisX, irisY, 39, min(55, aperture / 2 - 8), kEyePink);
        eyeSprite.fillEllipse(irisX + 1, irisY + 8, 25,
                              max(18, min(42, aperture / 2 - 18)), kEyePinkDark);
        drawHeartOnSprite(irisX, irisY - 2, 28, kEyePinkHeart);
        eyeSprite.fillCircle(irisX - 24, irisY - 25, 5, TFT_WHITE);
        eyeSprite.fillCircle(irisX + 25, irisY + 19, 3, kEyePinkGlow);
    } else {
        // Keep the familiar chibi eye and blue (or red error) iris visible.
        // Connection symbols are small overlays inside the pupil, not replacements
        // for the eyeball itself.
        const int irisRadiusY = min(58, aperture / 2 - 8);
        // A narrow outer colour ring gives each companion its own identity.
        // The main iris remains the dominant colour (green for Robyn, brown for Ben).
        eyeSprite.fillEllipse(irisX, irisY, 45, min(62, irisRadiusY + 5), irisOuter);
        eyeSprite.fillEllipse(irisX, irisY, 40, irisRadiusY, irisColor);
        eyeSprite.fillEllipse(irisX + 1, irisY + 9, 25,
                              max(18, irisRadiusY - 15), pupilColor);
        eyeSprite.fillCircle(irisX - 14, irisY - 22, 11, TFT_WHITE);
        eyeSprite.fillCircle(irisX + 14, irisY - 5, 5, sparkle);
        eyeSprite.fillCircle(irisX - 27, irisY + 20, 3, TFT_WHITE);

        if (mode == EYES_WIFI) {
            drawWifiGlyph(irisX, irisY - 1, iconColor);
        } else if (mode == EYES_SERVER) {
            drawServerGlyph(irisX, irisY - 1, iconColor);
        }
    }

    eyeSprite.drawLine(localCenterX - 48, eyeTop + 9,
                       localCenterX - 55, eyeTop + 1, outline);
    eyeSprite.drawLine(localCenterX + 48, eyeTop + 9,
                       localCenterX + 55, eyeTop + 1, outline);
    eyeSprite.pushSprite(spriteX, spriteY);
}

int16_t currentEyeBounce(uint32_t now) {
    if (faceReaction != FACE_RECEIVED) return 0;
    const uint32_t elapsed = now - faceReactionStartedAt;
    if (faceReactionUntil != 0 && now >= faceReactionUntil) return 0;
    const float phase = static_cast<float>(elapsed) / 900.0f;
    return static_cast<int16_t>(-7.0f * sinf(phase * 6.2831853f) * (1.0f - phase));
}

constexpr int kEyeHomeCenterY = 151;
uint16_t activityColor(PartnerActivity activity);
void drawOwnStatusBorder();
const char *activityLabel(PartnerActivity activity);
const char *compactActivityLabel(PartnerActivity activity);

bool connectionSetupLayoutActive() {
    // The connection composition is temporary: while Wi-Fi or authenticated
    // server connectivity is incomplete, move the face left and show the two
    // connection indicators on the right. Once both are ready, use the normal
    // centred home composition again.
    return !(wifiConnected && authenticated);
}

void drawEyes(uint32_t now) {
    // Partner activities and the temporary boot/connection screen use the
    // left-hand composition. The ordinary connected home screen is centred.
    const int centerY = kEyeHomeCenterY;
    const int bounce = currentEyeBounce(now);
    const bool sideLayout = connectionSetupLayoutActive() ||
                            partnerActivity != ACTIVITY_NONE;
    const int leftCenterX = sideLayout ? 88 : 158;
    const int rightCenterX = sideLayout ? 242 : 322;
    // Connectivity is shown in the right-hand indicator column, not inside
    // the irises. When Wi-Fi or the authenticated server connection fails,
    // override the personalised eye palette with the red error expression.
    // This is driven by the same flags used by the connection indicators.
    const EyeDisplayMode mode = EYES_NORMAL;
    const bool failed = wifiConnectionFailed || serverConnectionFailed;
    const bool pink = showMessageHearts && !failed;
    const bool sleeping = ownActivity == ACTIVITY_SLEEPING ||
                          partnerActivity == ACTIVITY_SLEEPING;
    const bool relaxed = ownActivity == ACTIVITY_BREAK ||
                         partnerActivity == ACTIVITY_BREAK;
    uint8_t leftOpen = blinkOpenPercent(now, true);
    uint8_t rightOpen = blinkOpenPercent(now, false);
    if (sleeping) {
        leftOpen = 0;
        rightOpen = 0;
    } else if (relaxed) {
        if (leftOpen > 76) leftOpen = 76;
        if (rightOpen > 76) rightOpen = 76;
    }
    drawEye(leftCenterX, centerY + bounce, gazeX, gazeY,
            leftOpen, mode, failed, pink);
    drawEye(rightCenterX, centerY + bounce, gazeX, gazeY,
            rightOpen, mode, failed, pink);
}

bool isSleepingExpression() {
    return ownActivity == ACTIVITY_SLEEPING || partnerActivity == ACTIVITY_SLEEPING;
}

void drawSleepZs() {
    // This small strip sits above the right eye and below the status dots.
    // It is deliberately separate from the eye sprites to avoid flicker.
    tft.fillRect(336, 18, 66, 48, kBg);
    if (ownActivity != ACTIVITY_SLEEPING || partnerActivity == ACTIVITY_SLEEPING ||
        uiMode == UI_MENU || uiMode == UI_STATUS_MENU) return;
    const uint8_t phase = sleepZFrame % 3;
    const int baseX = 340 + phase * 3;
    const int baseY = 39 - phase * 3;
    const uint16_t color = activityColor(ACTIVITY_SLEEPING);
    tft.setTextColor(color, kBg);
    tft.drawString("Z", baseX, baseY, 4);
    tft.drawString("z", baseX + 27, baseY - 12, 2);
    tft.drawString("z", baseX + 41, baseY - 20, 1);
    tft.setTextColor(TFT_WHITE, kBg);
}

void drawPartnerActivity();
void setNotice(const String &notice);

void drawHomeFooter() {
    tft.fillRect(0, 254, 480, 66, kBg);
    tft.setTextDatum(MC_DATUM);
    if (showMessageHearts) {
        tft.setTextColor(kEyePink, kBg);
        tft.drawString("A LITTLE MESSAGE FOR YOU", 240, 266, 2);
        tft.setTextColor(kMuted, kBg);
        tft.drawCentreString("TAP TO READ", 240, 294, 2);
    } else if (sentNoticeDisplayUntil != 0 && millis() < sentNoticeDisplayUntil) {
        // Temporary acknowledgements take priority, while the coloured border
        // continues to show the device owner's persistent activity.
        tft.setTextColor(kEyeBlueLight, kBg);
        tft.drawCentreString(shortText(lastNotice, 56), 240, 286, 2);
        tft.setTextColor(0x528A, kBg);
        tft.drawCentreString("TAP ANYWHERE", 240, 307, 1);
    } else if (ownActivity != ACTIVITY_NONE && partnerActivity != ACTIVITY_NONE) {
        tft.setTextColor(activityColor(ownActivity), kBg);
        tft.drawCentreString(String(localPersonName()) + ": " + activityDisplayLabel(ownActivity) +
                             "  |  " + partnerPersonName() + ": " + activityDisplayLabel(partnerActivity),
                             240, 278, 2);
        tft.setTextColor(0x528A, kBg);
        tft.drawCentreString("TAP ANYWHERE TO SEND A MESSAGE", 240, 307, 1);
    } else if (ownActivity != ACTIVITY_NONE) {
        tft.setTextColor(activityColor(ownActivity), kBg);
        tft.drawCentreString(String(localPersonName()) + ": " + activityDisplayLabel(ownActivity),
                             240, 278, 2);
        tft.setTextColor(0x528A, kBg);
        tft.drawCentreString("TAP ANYWHERE TO SEND A MESSAGE", 240, 307, 1);
    } else if (partnerActivity != ACTIVITY_NONE) {
        tft.setTextColor(activityColor(partnerActivity), kBg);
        tft.drawCentreString(String(partnerPersonName()) + ": " + activityDisplayLabel(partnerActivity),
                             240, 278, 2);
        tft.setTextColor(0x528A, kBg);
        tft.drawCentreString("TAP ANYWHERE TO SEND A MESSAGE", 240, 307, 1);
    } else {
        tft.setTextColor(kMuted, kBg);
        tft.drawCentreString(shortText(lastNotice, 56), 240, 286, 2);
        tft.setTextColor(0x528A, kBg);
        tft.drawCentreString("TAP ANYWHERE", 240, 307, 1);
    }
    tft.setTextDatum(TL_DATUM);
}

void drawMessageDetails() {
    // Keep the same footer band as the home screen. The message replaces the
    // "A LITTLE MESSAGE FOR YOU" heading instead of adding another line that
    // would force the eye area to move vertically.
    tft.fillRect(0, 254, 480, 66, kBg);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(TFT_WHITE, kBg);
    tft.drawCentreString(shortText(latestMessageContent, 42), 240, 264, 2);
    tft.setTextColor(kMuted, kBg);
    tft.drawCentreString("TAP AGAIN TO SEND A MESSAGE", 240, 297, 1);
    tft.setTextDatum(TL_DATUM);
}

void drawMessageScreen() {
    tft.fillScreen(kBg);
    if (connectionSetupLayoutActive()) {
        drawStatusDots();
        drawConnectionIndicators();
    }
    drawEyes(millis());
    drawPartnerActivity();
    drawSleepZs();
    drawMessageDetails();
    drawOwnStatusBorder();
}

void drawMenuButton(int x, int y, int w, int h, const char *label, uint16_t accent) {
    tft.fillRoundRect(x, y, w, h, 16, 0x1083);
    tft.drawRoundRect(x, y, w, h, 16, accent);
    drawHeart(x + 27, y + h / 2, 19, accent);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(TFT_WHITE, 0x1083);
    tft.drawCentreString(label, x + w / 2 + 16, y + h / 2 - 9, 2);
    tft.setTextDatum(TL_DATUM);
}

const char *activityLabel(PartnerActivity activity) {
    switch (activity) {
        case ACTIVITY_WORK: return "AT WORK";
        case ACTIVITY_UNIVERSITY: return "AT UNI";
        case ACTIVITY_BREAK: return "ON A BREAK";
        case ACTIVITY_SLEEPING: return "SLEEPING";
        default: return "";
    }
}

PartnerActivity parseActivityStatus(const String &status) {
    if (status == "work") return ACTIVITY_WORK;
    if (status == "university") return ACTIVITY_UNIVERSITY;
    if (status == "break") return ACTIVITY_BREAK;
    if (status == "sleeping") return ACTIVITY_SLEEPING;
    return ACTIVITY_NONE;
}

uint16_t activityColor(PartnerActivity activity) {
    switch (activity) {
        case ACTIVITY_WORK: return 0x65DF;       // soft cyan
        case ACTIVITY_UNIVERSITY: return 0xC79F; // lavender
        case ACTIVITY_BREAK: return 0xFD20;      // warm amber
        case ACTIVITY_SLEEPING: return 0xA6FF;   // sleepy periwinkle
        default: return kEyeBlueLight;
    }
}

const char *compactActivityLabel(PartnerActivity activity) {
    switch (activity) {
        case ACTIVITY_WORK: return "WORK";
        case ACTIVITY_UNIVERSITY: return "UNI";
        case ACTIVITY_BREAK: return "BREAK";
        case ACTIVITY_SLEEPING: return "SLEEP";
        default: return "FREE";
    }
}

void drawOwnStatusBorder() {
    // With no active status, do not paint black over the screen edges. When a
    // status is cleared, applyOwnActivity() schedules a full screen redraw that
    // removes every pixel of the old outer and inset borders cleanly.
    if (ownActivity == ACTIVITY_NONE) return;
    const uint16_t color = activityColor(ownActivity);
    // A bold, persistent 6px status frame. Draw it last so other screen
    // regions and the eye sprites never overwrite the status colour.
    tft.fillRect(0, 0, 480, 6, color);
    tft.fillRect(0, 314, 480, 6, color);
    tft.fillRect(0, 0, 6, 320, color);
    tft.fillRect(474, 0, 6, 320, color);
    tft.drawRoundRect(8, 8, 464, 304, 12, color);
}

void drawActivityGlyph(int cx, int cy, PartnerActivity activity,
                       uint16_t color, int scale) {
    const int s = max(1, scale);
    if (activity == ACTIVITY_WORK) {
        // Desktop monitor, stand and a tiny keyboard.
        tft.drawRoundRect(cx - 33*s, cy - 25*s, 66*s, 43*s, 5*s, color);
        tft.drawRect(cx - 27*s, cy - 19*s, 54*s, 31*s, color);
        tft.drawLine(cx, cy + 18*s, cx, cy + 27*s, color);
        tft.drawLine(cx - 15*s, cy + 27*s, cx + 15*s, cy + 27*s, color);
        tft.drawRoundRect(cx - 27*s, cy + 32*s, 54*s, 9*s, 3*s, color);
        tft.drawFastHLine(cx - 17*s, cy + 36*s, 34*s, color);
    } else if (activity == ACTIVITY_UNIVERSITY) {
        // Open book with a central spine and page lines.
        tft.drawLine(cx, cy - 22*s, cx, cy + 25*s, color);
        tft.drawLine(cx - 2*s, cy - 18*s, cx - 30*s, cy - 24*s, color);
        tft.drawLine(cx - 30*s, cy - 24*s, cx - 34*s, cy + 17*s, color);
        tft.drawLine(cx - 34*s, cy + 17*s, cx - 2*s, cy + 25*s, color);
        tft.drawLine(cx + 2*s, cy - 18*s, cx + 30*s, cy - 24*s, color);
        tft.drawLine(cx + 30*s, cy - 24*s, cx + 34*s, cy + 17*s, color);
        tft.drawLine(cx + 34*s, cy + 17*s, cx + 2*s, cy + 25*s, color);
        for (int row = 0; row < 3; ++row) {
            const int y = cy - 10*s + row * 10*s;
            tft.drawLine(cx - 26*s, y, cx - 8*s, y + 4*s, color);
            tft.drawLine(cx + 8*s, y + 4*s, cx + 26*s, y, color);
        }
    } else if (activity == ACTIVITY_BREAK) {
        // Mug, handle, saucer and two curls of steam.
        tft.drawRoundRect(cx - 22*s, cy - 9*s, 39*s, 31*s, 5*s, color);
        tft.drawCircle(cx + 20*s, cy + 3*s, 9*s, color);
        tft.drawLine(cx + 17*s, cy - 3*s, cx + 17*s, cy + 10*s, kBg);
        tft.drawLine(cx - 29*s, cy + 27*s, cx + 28*s, cy + 27*s, color);
        tft.drawLine(cx - 12*s, cy - 15*s, cx - 17*s, cy - 22*s, color);
        tft.drawLine(cx - 17*s, cy - 22*s, cx - 12*s, cy - 29*s, color);
        tft.drawLine(cx + 3*s, cy - 15*s, cx - 2*s, cy - 22*s, color);
        tft.drawLine(cx - 2*s, cy - 22*s, cx + 3*s, cy - 29*s, color);
    } else if (activity == ACTIVITY_SLEEPING) {
        // Restore the original partner-side crescent moon and floating Zs.
        // The eyes close on the left; this illustration fills the right-hand side.
        tft.drawCircle(cx - 5*s, cy + 3*s, 24*s, color);
        tft.fillCircle(cx + 7*s, cy - 7*s, 22*s, kBg);
        const uint8_t phase = sleepZFrame % 3;
        tft.setTextColor(color, kBg);
        tft.drawString("Z", cx + 18*s + phase*2, cy - 35*s - phase*2, 4);
        tft.drawString("z", cx + 33*s + phase*2, cy - 17*s - phase*2, 2);
        tft.setTextColor(TFT_WHITE, kBg);
    }
}

void applyPartnerActivity(PartnerActivity activity) {
    if (partnerActivity == activity) return;
    partnerActivity = activity;
    // Partner activity moves the face into the left-hand composition and
    // places the activity prop to the right.
    dirtyRegions |= DIRTY_ACTIVITY | DIRTY_FOOTER | DIRTY_EYES;
    if (partnerActivity == ACTIVITY_WORK) {
        gazeTargetX = 18;
        gazeTargetY = 2;
    } else if (partnerActivity == ACTIVITY_UNIVERSITY) {
        gazeTargetX = 12;
        gazeTargetY = 12;
    } else {
        gazeTargetX = 0;
        gazeTargetY = 0;
    }
    lastSleepZFrameAt = 0;
}

void applyOwnActivity(PartnerActivity activity) {
    if (ownActivity == activity) return;
    const bool clearingExistingStatus =
        ownActivity != ACTIVITY_NONE && activity == ACTIVITY_NONE;
    ownActivity = activity;
    // Clearing the status must remove the inset rounded frame as well as the
    // thick outside edge. A complete scene redraw is the safest clean erase.
    if (clearingExistingStatus) fullRedrawNeeded = true;
    // The owner's eyes stay at home coordinates; activity changes are shown
    // by their coloured frame and a status-specific facial expression.
    dirtyRegions |= DIRTY_OWN_STATUS | DIRTY_EYES | DIRTY_FOOTER;
    nextGazeAt = millis() + 500;
    if (activity == ACTIVITY_SLEEPING) {
        gazeTargetX = 0;
        gazeTargetY = 0;
        blinkActive = false;
    } else if (activity == ACTIVITY_WORK) {
        gazeTargetY = 3;
    } else if (activity == ACTIVITY_UNIVERSITY) {
        gazeTargetY = 12;
    } else if (activity == ACTIVITY_BREAK) {
        gazeTargetY = 4;
    } else {
        gazeTargetX = 0;
        gazeTargetY = 0;
    }
    lastSleepZFrameAt = 0;
}

void applyPartnerStatusSnapshot(JsonArray statuses) {
    PartnerActivity latestPartner = ACTIVITY_NONE;
    PartnerActivity latestOwn = ACTIVITY_NONE;
    for (JsonObject status : statuses) {
        const String deviceId = status["device_id"].as<String>();
        const PartnerActivity activity = parseActivityStatus(status["status"] | "");
        if (deviceId == PARTNER_DEVICE_ID) latestPartner = activity;
        else if (deviceId == DEVICE_ID) latestOwn = activity;
    }
    applyPartnerActivity(latestPartner);
    applyOwnActivity(latestOwn);
}

void drawPartnerActivity() {
    if (partnerActivity == ACTIVITY_NONE) return;
    // Keep the partner activity prop vertically centred in the right-hand
    // half of the established side-by-side activity composition.
    drawActivityGlyph(394, 148, partnerActivity, activityColor(partnerActivity), 1);
}

void drawActionButton(int x, int y, int w, int h, const char *label, uint16_t accent) {
    tft.fillRoundRect(x, y, w, h, 12, 0x1083);
    tft.drawRoundRect(x, y, w, h, 12, accent);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(TFT_WHITE, 0x1083);
    tft.drawCentreString(label, x + w / 2, y + h / 2 - 1, 2);
    tft.setTextDatum(TL_DATUM);
}

void drawStatusTile(int x, int y, int w, int h, const char *label,
                    PartnerActivity activity, uint16_t accent) {
    tft.fillRoundRect(x, y, w, h, 13, 0x1083);
    tft.drawRoundRect(x, y, w, h, 13, accent);
    drawActivityGlyph(x + 48, y + h / 2 - 2, activity, accent, 1);
    tft.setTextDatum(ML_DATUM);
    tft.setTextColor(TFT_WHITE, 0x1083);
    tft.drawString(label, x + 91, y + h / 2 - 8, 2);
    tft.setTextDatum(TL_DATUM);
}

void drawStatusMenuScreen() {
    tft.fillScreen(kBg);
    drawStatusDots();
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(TFT_WHITE, kBg);
    tft.drawCentreString("WHAT ARE YOU UP TO?", 240, 18, 4);
    tft.setTextColor(kMuted, kBg);
    tft.drawCentreString("Let your person know", 240, 48, 2);
    drawStatusTile(20, 76, 212, 68, "AT WORK", ACTIVITY_WORK, activityColor(ACTIVITY_WORK));
    drawStatusTile(248, 76, 212, 68, "AT UNI", ACTIVITY_UNIVERSITY, activityColor(ACTIVITY_UNIVERSITY));
    drawStatusTile(20, 158, 212, 68, "ON A BREAK", ACTIVITY_BREAK, activityColor(ACTIVITY_BREAK));
    drawStatusTile(248, 158, 212, 68, "SLEEPING", ACTIVITY_SLEEPING, activityColor(ACTIVITY_SLEEPING));
    drawActionButton(20, 250, 212, 44, "CLEAR STATUS", kEyeErrorLight);
    drawActionButton(248, 250, 212, 44, "BACK", kStatusRing);
    drawOwnStatusBorder();
}

void sendStatusUpdate(const char *status) {
    if (!authenticated || !websocketTransportConnected) {
        setNotice("Connect to Love Link to update status");
        return;
    }
    JsonDocument frame;
    frame["type"] = "set_status";
    frame["status"] = status;
    pendingOwnActivity = parseActivityStatus(String(status));
    ownStatusAwaitingAcceptance = true;
    sendWsJson(frame);
    setNotice("Updating your status...");
}

void enterStatusMenu() {
    uiMode = UI_STATUS_MENU;
    setNotice("Choose your activity");
    fullRedrawNeeded = true;
}

void chooseStatus(const char *status) {
    sendStatusUpdate(status);
    uiMode = UI_HOME;
    fullRedrawNeeded = true;
    dirtyRegions |= DIRTY_STATUS | DIRTY_EYES | DIRTY_FOOTER;
}

void drawMenuScreen() {
    tft.fillScreen(kBg);
    drawStatusDots();
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(TFT_WHITE, kBg);
    tft.drawCentreString("SEND A LITTLE MESSAGE", 240, 18, 4);
    tft.setTextColor(kMuted, kBg);
    tft.drawCentreString("Pick one to send", 240, 48, 2);

    drawMenuButton(20, 76, 212, 68, "I MISS YOU", kMenuPink);
    drawMenuButton(248, 76, 212, 68, "THINKING OF YOU", kEyeBlueLight);
    drawMenuButton(20, 158, 212, 68, "A HUG FOR YOU", kMenuPurple);
    drawMenuButton(248, 158, 212, 68, "YOU'RE MY FAVE", kMenuMint);

    drawActionButton(42, 250, 166, 44, "BACK", kStatusRing);
    drawActionButton(272, 250, 166, 44, "STATUS", kMenuPurple);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(kMuted, kBg);
    tft.drawCentreString(shortText(lastNotice, 52), 240, 307, 1);
    tft.setTextDatum(TL_DATUM);
    drawOwnStatusBorder();
}

void drawHomeScreen() {
    tft.fillScreen(kBg);
    if (connectionSetupLayoutActive()) {
        drawStatusDots();
        drawConnectionIndicators();
    }
    drawEyes(millis());
    drawPartnerActivity();
    drawSleepZs();
    drawHomeFooter();
    drawOwnStatusBorder();
}

void refreshDirtyRegions() {
    if (fullRedrawNeeded) {
        if (uiMode == UI_MENU) drawMenuScreen();
        else if (uiMode == UI_STATUS_MENU) drawStatusMenuScreen();
        else if (uiMode == UI_MESSAGE) drawMessageScreen();
        else drawHomeScreen();
        fullRedrawNeeded = false;
        dirtyRegions = DIRTY_NONE;
        return;
    }

    const uint8_t pending = dirtyRegions;
    if (pending == DIRTY_NONE) return;
    dirtyRegions = DIRTY_NONE;

    if (pending & DIRTY_STATUS) {
        if (connectionSetupLayoutActive() &&
            (uiMode == UI_HOME || uiMode == UI_MESSAGE)) {
            drawStatusDots();
            drawConnectionIndicators();
        }
    }
    if (pending & DIRTY_ACTIVITY) {
        if (uiMode == UI_HOME || uiMode == UI_MESSAGE) {
            tft.fillRect(0, 46, 480, 207, kBg);
            drawEyes(millis());
            drawPartnerActivity();
            drawSleepZs();
            if (connectionSetupLayoutActive()) {
                drawStatusDots();
                drawConnectionIndicators();
            }
        }
    } else if (uiMode != UI_MENU && uiMode != UI_STATUS_MENU && (pending & DIRTY_EYES)) {
        drawEyes(millis());
        drawSleepZs();
    }
    if (pending & DIRTY_FOOTER) {
        if (uiMode == UI_HOME) drawHomeFooter();
        else if (uiMode == UI_MESSAGE) drawMessageDetails();
        else if (uiMode == UI_MENU) {
            tft.fillRect(0, 296, 480, 24, kBg);
            tft.setTextDatum(MC_DATUM);
            tft.setTextColor(kMuted, kBg);
            tft.drawCentreString(shortText(lastNotice, 52), 240, 307, 1);
            tft.setTextDatum(TL_DATUM);
        }
    }
    // Draw the frame last after every dirty-region update. Status dots and the
    // right-hand connection panel touch areas near the top/right screen edges,
    // so always restore the owner's frame after those partial repaints too.
    if (uiMode == UI_HOME || uiMode == UI_MESSAGE ||
        uiMode == UI_MENU || uiMode == UI_STATUS_MENU) {
        drawOwnStatusBorder();
    }
}

void startFaceReaction(FaceReaction reaction, uint32_t durationMs) {
    faceReaction = reaction;
    faceReactionStartedAt = millis();
    faceReactionUntil = durationMs ? faceReactionStartedAt + durationMs : 0;
    if (reaction == FACE_SENDING) {
        gazeTargetX = 0;
        gazeTargetY = 12;
    } else if (reaction == FACE_RECEIVED) {
        gazeTargetX = 0;
        gazeTargetY = -8;
    } else if (reaction == FACE_SENT) {
        gazeTargetX = 8;
        gazeTargetY = -2;
    } else if (reaction == FACE_NEUTRAL) {
        gazeTargetX = 0;
        gazeTargetY = 0;
    }
    dirtyRegions |= DIRTY_EYES;
}

void tickEyeAnimation() {
    if (uiMode == UI_MENU || uiMode == UI_STATUS_MENU) return;
    const uint32_t now = millis();
    if (now - lastEyeFrameAt < 40) return;
    lastEyeFrameAt = now;

    bool redrawEyes = false;
    const int16_t oldGazeX = gazeX;
    const int16_t oldGazeY = gazeY;

    const PartnerActivity expressionActivity = ownActivity != ACTIVITY_NONE
        ? ownActivity : partnerActivity;
    if (uiMode == UI_HOME && faceReaction == FACE_NEUTRAL && now >= nextGazeAt &&
        !isSleepingExpression()) {
        if (expressionActivity == ACTIVITY_WORK) {
            // Focused work eyes glance between a monitor and the room.
            static const int8_t workGazeX[] = {-17, -8, 12, 19, 0};
            gazeTargetX = workGazeX[randomBetween(0, 4)];
            gazeTargetY = static_cast<int8_t>(randomBetween(0, 5));
            nextGazeAt = now + randomBetween(1300, 2600);
        } else if (expressionActivity == ACTIVITY_UNIVERSITY) {
            // Reading eyes spend most of their time looking down at a page.
            static const int8_t readingGazeX[] = {-7, 0, 6, 0};
            gazeTargetX = readingGazeX[randomBetween(0, 3)];
            gazeTargetY = static_cast<int8_t>(randomBetween(10, 16));
            nextGazeAt = now + randomBetween(1900, 3600);
        } else if (expressionActivity == ACTIVITY_BREAK) {
            // A slower, relaxed drift while taking a break.
            static const int8_t breakGazeX[] = {-8, 0, 8, 0};
            gazeTargetX = breakGazeX[randomBetween(0, 3)];
            gazeTargetY = static_cast<int8_t>(randomBetween(1, 5));
            nextGazeAt = now + randomBetween(3300, 6200);
        } else {
            static const int8_t gazeChoicesX[] = {-22, -14, 0, 14, 22, 0};
            static const int8_t gazeChoicesY[] = {-10, 0, 8, 0, -5};
            gazeTargetX = gazeChoicesX[randomBetween(0, 5)];
            gazeTargetY = gazeChoicesY[randomBetween(0, 4)];
            nextGazeAt = now + randomBetween(2200, 5200);
        }
    }
    if (isSleepingExpression()) {
        gazeTargetX = 0;
        gazeTargetY = 0;
        if (blinkActive) blinkActive = false;
        if (now - lastSleepZFrameAt >= 520) {
            lastSleepZFrameAt = now;
            sleepZFrame = static_cast<uint8_t>((sleepZFrame + 1) % 3);
            drawSleepZs();
        }
    }

    if (faceReaction == FACE_SENDING) {
        gazeTargetX = 0;
        gazeTargetY = 12;
    }
    if (!wifiConnected || !authenticated) {
        // Keep the connection glyphs neatly centred inside both eyes.
        gazeTargetX = 0;
        gazeTargetY = 0;
    }

    // Smooth pupil travel in small increments; each frame only touches the eye regions.
    gazeX += (gazeTargetX - gazeX) / 3;
    gazeY += (gazeTargetY - gazeY) / 3;
    if (abs(gazeTargetX - gazeX) <= 2) gazeX = gazeTargetX;
    if (abs(gazeTargetY - gazeY) <= 2) gazeY = gazeTargetY;
    if (gazeX != oldGazeX || gazeY != oldGazeY) redrawEyes = true;

    if (faceReaction == FACE_SENT && faceReactionUntil != 0 && now >= faceReactionUntil) {
        faceReaction = FACE_NEUTRAL;
        gazeTargetX = 0;
        gazeTargetY = 0;
        nextGazeAt = now + randomBetween(1800, 3600);
        redrawEyes = true;
    }
    if (faceReaction == FACE_RECEIVED && faceReactionUntil != 0 && now >= faceReactionUntil) {
        faceReaction = FACE_NEUTRAL;
        nextGazeAt = now + randomBetween(1800, 3600);
        redrawEyes = true;
    }

    if (!isSleepingExpression() && !blinkActive && faceReaction != FACE_SENT && now >= nextBlinkAt) {
        const uint32_t style = randomBetween(0, 7);
        blinkStyle = style == 0 ? BLINK_LEFT : (style == 1 ? BLINK_RIGHT : BLINK_BOTH);
        blinkDurationMs = static_cast<uint16_t>(randomBetween(145, 205));
        blinkStartedAt = now;
        blinkActive = true;
        redrawEyes = true;
    } else if (blinkActive) {
        redrawEyes = true;
        if (now - blinkStartedAt >= blinkDurationMs) {
            blinkActive = false;
            nextBlinkAt = now + randomBetween(2600, 6200);
        }
    }

    if (faceReaction == FACE_SENT || faceReaction == FACE_RECEIVED) redrawEyes = true;
    if (redrawEyes) drawEyes(now);
}

void setNotice(const String &notice) {
    lastNotice = notice;
    if (notice == "Message sent!" || notice == "Message queued" ||
        notice == "Message delivered" || notice == "Message read" ||
        notice == "They read your message!" || notice == "Status updated!") {
        sentNoticeDisplayUntil = millis() + kSentNoticeDisplayMs;
    } else {
        sentNoticeDisplayUntil = 0;
    }
    dirtyRegions |= DIRTY_FOOTER;
    Serial.println(notice);
}

void sendAuthFrame() {
    JsonDocument auth;
    auth["type"] = "authenticate";
    auth["token"] = DEVICE_TOKEN;
    sendWsJson(auth);
    setNotice("Authenticating with Love Link...");
}

void handleMessageAccepted(const JsonDocument &event);
void handleMessageRejected(const JsonDocument &event);

void handleWebSocketText(uint8_t *payload, size_t length) {
    JsonDocument event;
    DeserializationError error = deserializeJson(event, payload, length);
    if (error) {
        Serial.printf("Invalid WebSocket JSON: %s\n", error.c_str());
        return;
    }

    const String type = event["type"] | "";
    if (type == "connected") {
        authenticated = true;
        serverConnectionFailed = false;
        serverAttemptStartedAt = 0;
        partnerOnline = false;
        dirtyRegions |= DIRTY_STATUS | DIRTY_EYES;
        JsonArray online = event["online_devices"].as<JsonArray>();
        for (JsonVariant device : online) {
            if (device.as<String>() == PARTNER_DEVICE_ID) partnerOnline = true;
        }
        applyPartnerStatusSnapshot(event["statuses"].as<JsonArray>());
        lastHeartbeatAt = millis();
        lastPendingSendAttemptAt = millis() - kPendingSendRetryMs;
        setNotice("Connected to Love Link");
        return;
    }

    if (type == "presence") {
        if (event["device_id"].as<String>() == PARTNER_DEVICE_ID) {
            partnerOnline = event["online"] | false;
            
            setNotice(String(partnerPersonName()) + (partnerOnline ? " is online" : " went offline"));
        }
        return;
    }

    if (type == "pong") {
        lastHeartbeatAt = millis();
        return;
    }

    if (type == "message") {
        if (!persistIncomingMessage(event)) return;
        // Save locally before ACK. If this device reboots, the inbox survives.
        sendAck(event["message_id"].as<String>());
        setNotice("Message saved and acknowledged");
        return;
    }

    if (type == "message_accepted") {
        handleMessageAccepted(event);
        return;
    }

    if (type == "message_rejected") {
        handleMessageRejected(event);
        return;
    }

    if (type == "delivery_update") {
        const String status = event["status"] | "updated";
        if (status == "read") {
            setNotice("They read your message!");
            startFaceReaction(FACE_SENT, 900);
        } else {
            setNotice(String("Message ") + status);
        }
        return;
    }

    if (type == "status_snapshot") {
        applyPartnerStatusSnapshot(event["statuses"].as<JsonArray>());
        return;
    }

    if (type == "status_update") {
        const String changedDevice = event["device_id"] | "";
        const PartnerActivity changedActivity = parseActivityStatus(event["status"] | "");
        if (changedDevice == PARTNER_DEVICE_ID) applyPartnerActivity(changedActivity);
        else if (changedDevice == DEVICE_ID) applyOwnActivity(changedActivity);
        return;
    }

    if (type == "status_accepted") {
        PartnerActivity acceptedActivity = parseActivityStatus(event["status"] | "");
        if (ownStatusAwaitingAcceptance) {
            acceptedActivity = pendingOwnActivity;
            ownStatusAwaitingAcceptance = false;
            pendingOwnActivity = ACTIVITY_NONE;
        }
        applyOwnActivity(acceptedActivity);
        setNotice("Status updated!");
        startFaceReaction(FACE_SENT, 900);
        return;
    }

    if (type == "status_rejected") {
        ownStatusAwaitingAcceptance = false;
        pendingOwnActivity = ACTIVITY_NONE;
        const String detail = event["detail"] | "Status update rejected";
        setNotice(detail);
        return;
    }

    if (type == "error") {
        const char *detail = event["detail"] | "unknown error";
        if (!authenticated && wifiConnected) {
            serverConnectionFailed = true;
            dirtyRegions |= DIRTY_STATUS | DIRTY_EYES;
        }
        setNotice(String("Server: ") + detail);
        return;
    }

    Serial.printf("Unhandled server event: %s\n", type.c_str());
}

void webSocketEvent(WStype_t type, uint8_t *payload, size_t length) {
    switch (type) {
        case WStype_CONNECTED:
            websocketTransportConnected = true;
            authenticated = false;
            serverConnectionFailed = false;
            serverAttemptStartedAt = millis();
            partnerOnline = false;
            dirtyRegions |= DIRTY_STATUS | DIRTY_EYES;
            Serial.println("WebSocket transport connected.");
            sendAuthFrame();
            break;

        case WStype_DISCONNECTED:
            websocketTransportConnected = false;
            authenticated = false;
            partnerOnline = false;
            serverConnectionFailed = wifiConnected;
            dirtyRegions |= DIRTY_STATUS | DIRTY_EYES;
            setNotice("Server connection lost - reconnecting");
            break;

        case WStype_TEXT:
            handleWebSocketText(payload, length);
            break;

        case WStype_ERROR:
            serverConnectionFailed = wifiConnected;
            dirtyRegions |= DIRTY_STATUS | DIRTY_EYES;
            Serial.println("WebSocket error (check TLS, Wi-Fi and server logs).");
            setNotice("WebSocket error");
            break;

        default:
            break;
    }
}

void startWebSocket() {
    if (websocketStarted || !timeSynced || WiFi.status() != WL_CONNECTED) return;
    serverAttemptStartedAt = millis();
    serverConnectionFailed = false;
    dirtyRegions |= DIRTY_STATUS | DIRTY_EYES;
    const String path = websocketPath();
    Serial.printf("Connecting securely to wss://%s:%u%s\n", LOVE_LINK_HOST, LOVE_LINK_PORT, path.c_str());
    webSocket.onEvent(webSocketEvent);
    webSocket.setReconnectInterval(5000);
    webSocket.beginSslWithCA(LOVE_LINK_HOST, LOVE_LINK_PORT, path.c_str(), LOVE_LINK_ROOT_CA);
    websocketStarted = true;
}

void startNetworkTimeSync() {
    // TLS certificate validation needs a plausible wall clock; ESP32 starts
    // without a battery-backed RTC, so obtain UTC from NTP before opening WSS.
    configTime(0, 0, "pool.ntp.org", "time.cloudflare.com");
    ntpRetryAt = millis();
    setNotice("Syncing time for secure connection...");
}

void connectWifi() {
    wifiAttemptStartedAt = millis();
    wifiConnectionFailed = false;
    dirtyRegions |= DIRTY_STATUS | DIRTY_EYES;
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.persistent(false);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    setNotice("Connecting to Wi-Fi...");
}

void sendHeartbeatIfDue() {
    if (!authenticated) return;
    const uint32_t now = millis();
    if (now - lastHeartbeatAt < kHeartbeatIntervalMs) return;

    JsonDocument heartbeat;
    heartbeat["type"] = "heartbeat";
    heartbeat["uptime_ms"] = now;
    sendWsJson(heartbeat);
    lastHeartbeatAt = now;
}

bool readPendingOutbox(String &clientMessageId, String &content) {
    preferences.begin("lovelink", true);
    const bool hasIdKey = preferences.isKey("out_id");
    const bool hasTextKey = preferences.isKey("out_text");
    if (hasIdKey && hasTextKey) {
        clientMessageId = preferences.getString("out_id", "");
        content = preferences.getString("out_text", "");
    }
    preferences.end();
    return !clientMessageId.isEmpty() && !content.isEmpty();
}

bool clearPendingOutboxIfMatches(const String &clientMessageId) {
    preferences.begin("lovelink", false);
    const bool hasIdKey = preferences.isKey("out_id");
    const String storedId = hasIdKey ? preferences.getString("out_id", "") : String();
    const bool matches = !storedId.isEmpty() && storedId == clientMessageId;
    if (matches) {
        preferences.remove("out_id");
        preferences.remove("out_text");
    }
    preferences.end();
    return matches;
}

bool transmitPendingMessageOverWebSocket(const char *notice) {
    if (!authenticated || !websocketTransportConnected) return false;

    String clientMessageId;
    String content;
    if (!readPendingOutbox(clientMessageId, content)) {
        sendTaskBusy = false;
        sendFrameAwaitingAcceptance = false;
        return false;
    }

    JsonDocument frame;
    frame["type"] = "send_message";
    frame["recipient_id"] = PARTNER_DEVICE_ID;
    frame["content"] = content;
    frame["client_message_id"] = clientMessageId;

    // WebSocketsClient queues this frame on the existing connection. If it is
    // lost during a disconnect, the acceptance timeout resends the same ID.
    sendWsJson(frame);

    sendTaskBusy = true;
    sendFrameAwaitingAcceptance = true;
    lastPendingSendAttemptAt = millis();
    pendingSendSentAt = lastPendingSendAttemptAt;
    Serial.printf("WebSocket message submission sent: client_message_id=%s\n",
                  clientMessageId.c_str());
    setNotice(notice);
    startFaceReaction(FACE_SENDING);
    return true;
}

bool startPendingMessageSend(const char *notice) {
    sendTaskBusy = true;
    if (!authenticated || !websocketTransportConnected) {
        sendFrameAwaitingAcceptance = false;
        lastPendingSendAttemptAt = millis() - kPendingSendRetryMs;
        setNotice("Saved - waiting for Love Link...");
        startFaceReaction(FACE_SENDING);
        return true;
    }
    if (sendFrameAwaitingAcceptance) return true;
    return transmitPendingMessageOverWebSocket(notice);
}

void handleMessageAccepted(const JsonDocument &event) {
    const String clientMessageId = event["client_message_id"] | "";
    if (clientMessageId.isEmpty()) return;

    if (!clearPendingOutboxIfMatches(clientMessageId)) {
        Serial.printf("Ignoring acceptance for non-pending message: %s\n",
                      clientMessageId.c_str());
        return;
    }

    const String messageId = event["message_id"] | "";
    const String status = event["status"] | "queued";
    sendTaskBusy = false;
    sendFrameAwaitingAcceptance = false;
    lastPendingSendAttemptAt = 0;
    Serial.printf("Message accepted over WebSocket: message_id=%s status=%s\n",
                  messageId.c_str(), status.c_str());
    setNotice("Message sent!");
    startFaceReaction(FACE_SENT, 900);
}

void handleMessageRejected(const JsonDocument &event) {
    const String clientMessageId = event["client_message_id"] | "";
    String pendingId;
    String pendingContent;
    if (!readPendingOutbox(pendingId, pendingContent) || pendingId != clientMessageId) return;

    sendFrameAwaitingAcceptance = false;
    lastPendingSendAttemptAt = millis();
    const String detail = event["detail"] | "Request rejected";
    const int statusCode = event["status_code"] | 0;
    Serial.printf("Message submission rejected: status=%d detail=%s\n",
                  statusCode, detail.c_str());
    setNotice(String("Send rejected: ") + detail);
    startFaceReaction(FACE_NEUTRAL);
}

void retryPendingMessageIfDue() {
    const uint32_t now = millis();
    if (sendFrameAwaitingAcceptance &&
        now - pendingSendSentAt < kMessageAcceptanceTimeoutMs) {
        return;
    }
    if (now - lastPendingSendAttemptAt < kPendingSendRetryMs) return;

    String clientMessageId;
    String content;
    if (!readPendingOutbox(clientMessageId, content)) {
        sendTaskBusy = false;
        sendFrameAwaitingAcceptance = false;
        return;
    }

    sendTaskBusy = true;
    if (!authenticated || !websocketTransportConnected) {
        sendFrameAwaitingAcceptance = false;
        lastPendingSendAttemptAt = now;
        return;
    }

    sendFrameAwaitingAcceptance = false;
    transmitPendingMessageOverWebSocket("Retrying message submission...");
}

bool queueAndSendMessage(const String &content) {
    if (sendTaskBusy) {
        setNotice("A message is already waiting to send...");
        return false;
    }

    preferences.begin("lovelink", false);
    const bool hasExistingId = preferences.isKey("out_id");
    const String existingId = hasExistingId ? preferences.getString("out_id", "") : String();
    if (!hasExistingId || existingId.isEmpty()) {
        preferences.putString("out_id", makeUuid());
        preferences.putString("out_text", content);
    }
    preferences.end();

    sendTaskBusy = true;
    sendFrameAwaitingAcceptance = false;
    lastPendingSendAttemptAt = millis() - kPendingSendRetryMs;
    return startPendingMessageSend(existingId.isEmpty()
        ? "Sending message..."
        : "Retrying your previous unsent message...");
}

void markLatestRead() {
    if (latestMessageId.isEmpty() || !inboxHasUnread) return;
    if (!markLatestReadLocally()) {
        setNotice("Could not update local inbox");
        return;
    }
    // The local read state is durable. A live WebSocket receipt is sent when
    // authenticated; this path never performs blocking HTTPS on a touch.
    sendRead(latestMessageId);
    setNotice("Marked as read");
}

void enterMessageReader() {
    uiMode = UI_MESSAGE;
    if (inboxHasUnread) markLatestRead();
    else showMessageHearts = false;
    readMessageDisplayUntil = millis() + kReadMessageDisplayMs;
    setNotice("Message opened");
    fullRedrawNeeded = true;
}

void enterMessageMenu() {
    if (inboxHasUnread) markLatestRead();
    showMessageHearts = false;
    uiMode = UI_MENU;
    setNotice("Choose a message to send");
    fullRedrawNeeded = true;
}

void returnToHome() {
    uiMode = UI_HOME;
    showMessageHearts = false;
    fullRedrawNeeded = true;
    dirtyRegions |= DIRTY_STATUS | DIRTY_EYES | DIRTY_FOOTER;
}

void chooseMenuMessage(const String &content) {
    if (queueAndSendMessage(content)) {
        returnToHome();
    }
}

void tickTransientMessageDisplays() {
    const uint32_t now = millis();

    if (sentNoticeDisplayUntil != 0 && now >= sentNoticeDisplayUntil) {
        sentNoticeDisplayUntil = 0;
        if (lastNotice == "Message sent!" || lastNotice == "They read your message!" ||
            lastNotice == "Status updated!") {
            lastNotice = "Tap anywhere to send a little message";
            if (uiMode == UI_HOME) dirtyRegions |= DIRTY_FOOTER;
        }
    }

    if (readMessageDisplayUntil != 0 && now >= readMessageDisplayUntil) {
        readMessageDisplayUntil = 0;
        const bool readerWasVisible = uiMode == UI_MESSAGE;
        if (readerWasVisible) {
            uiMode = UI_HOME;
            fullRedrawNeeded = true;
            dirtyRegions |= DIRTY_STATUS | DIRTY_EYES | DIRTY_FOOTER;
        }

        // Keep the durable inbox entry for deduplication/history, but remove its
        // transient on-screen presentation after ten seconds.
        latestMessageContent = "";
        latestMessageId = "";
        latestMessageSender = "";

        // Only clear message-related notices; preserve a newer connectivity error.
        if (lastNotice == "Message opened" || lastNotice == "Marked as read" ||
            lastNotice == "Message saved and acknowledged" ||
            lastNotice == "New message received") {
            lastNotice = "Tap anywhere to send a little message";
        }
        if (uiMode == UI_HOME) dirtyRegions |= DIRTY_FOOTER;
        Serial.println("Read message display expired after 10 seconds.");
    }
}

void handleStatusMenuTouch(uint16_t x, uint16_t y);

void handleTouch() {
    uint16_t rawX = 0;
    uint16_t rawY = 0;
    const bool down = tft.getTouch(&rawX, &rawY, 600);
    if (!down) {
        touchWasDown = false;
        return;
    }
    if (touchWasDown) return;
    touchWasDown = true;

    // FREENOVE's 4-inch example maps the calibrated portrait touch axes
    // into the landscape coordinates used after setRotation(1).
    const uint16_t x = map(rawY, 0, tft.height(), 0, tft.width());
    const uint16_t y = map(rawX, 0, tft.width(), 0, tft.height());
    Serial.printf("Touch: raw=(%u,%u) mapped=(%u,%u)\n", rawX, rawY, x, y);

    if (uiMode == UI_STATUS_MENU) {
        handleStatusMenuTouch(x, y);
        return;
    }

    if (uiMode == UI_HOME) {
        if (inboxHasUnread || showMessageHearts) enterMessageReader();
        else enterMessageMenu();
        return;
    }
    if (uiMode == UI_MESSAGE) {
        enterMessageMenu();
        return;
    }

    if (y >= 76 && y <= 144) {
        if (x >= 20 && x <= 232) chooseMenuMessage("I miss you ❤️");
        else if (x >= 248 && x <= 460) chooseMenuMessage("Thinking of you ❤️");
        return;
    }
    if (y >= 158 && y <= 226) {
        if (x >= 20 && x <= 232) chooseMenuMessage("Sending you a hug ❤️");
        else if (x >= 248 && x <= 460) chooseMenuMessage("You're my favourite person ❤️");
        return;
    }
    if (y >= 245 && y <= 302) {
        if (x >= 240) enterStatusMenu();
        else returnToHome();
        return;
    }
}

void handleStatusMenuTouch(uint16_t x, uint16_t y) {
    if (y >= 76 && y <= 144) {
        if (x < 240) chooseStatus("work");
        else chooseStatus("university");
        return;
    }
    if (y >= 158 && y <= 226) {
        if (x < 240) chooseStatus("break");
        else chooseStatus("sleeping");
        return;
    }
    if (y >= 245 && y <= 302) {
        if (x < 240) chooseStatus("clear");
        else returnToHome();
    }
}

void restoreLatestInboxMessage() {
    JsonDocument inbox;
    if (!loadInbox(inbox)) return;
    JsonArray messages = inbox["messages"].as<JsonArray>();
    if (messages.size() == 0) return;
    JsonObject latest = messages[messages.size() - 1];
    latestMessageId = latest["message_id"].as<String>();
    latestMessageSender = latest["sender_id"].as<String>();
    latestMessageContent = latest["content"].as<String>();
    inboxHasUnread = !(latest["read"] | false);
    showMessageHearts = inboxHasUnread;
}

} // namespace

void setup() {
    Serial.begin(115200);
    delay(250);
    Serial.println();
    Serial.println("====================================");
    Serial.println(" Love Link - FREENOVE FNK0114S 4.0");
    Serial.println(" Firmware v0.5.6 - red error eyes when Wi-Fi or server connection fails");
    Serial.println("====================================");

    pinMode(TFT_BL, OUTPUT);
    digitalWrite(TFT_BL, HIGH);
    tft.init();
    tft.setRotation(1); // Landscape: 480 x 320
    eyeSprite.setColorDepth(16);
    eyeSpriteReady = eyeSprite.createSprite(162, 208) != nullptr;
    uint8_t eyeSpriteDepth = 16;
    if (!eyeSpriteReady) {
        // A smaller 8-bit sprite is a safe fallback on a memory-constrained build.
        eyeSprite.setColorDepth(8);
        eyeSpriteReady = eyeSprite.createSprite(162, 208) != nullptr;
        eyeSpriteDepth = 8;
    }
    if (eyeSpriteReady) {
        Serial.printf("Eye sprite ready (%u-bit, 162x208). Free heap: %u bytes\n",
                      eyeSpriteDepth, ESP.getFreeHeap());
    } else {
        Serial.printf("ERROR: Could not allocate eye sprite. Free heap: %u bytes\n",
                      ESP.getFreeHeap());
    }
    uint16_t touchCalibration[5] = {286, 3534, 283, 3600, 6};
    tft.setTouch(touchCalibration);
    tft.fillScreen(kBg);
    nextGazeAt = millis() + randomBetween(1200, 2600);
    nextBlinkAt = millis() + randomBetween(1800, 4200);
    lastEyeFrameAt = millis();

    if (!LittleFS.begin(true)) {
        Serial.println("LittleFS mount failed.");
        lastNotice = "Local storage unavailable";
    } else {
        restoreLatestInboxMessage();
        Serial.println("LittleFS ready.");
    }

    Serial.println("WebSocket message sender ready (durable outbox enabled).");

    connectWifi();
}

void loop() {
    webSocket.loop();

    const uint32_t now = millis();
    const bool nowWifiConnected = WiFi.status() == WL_CONNECTED;
    if (nowWifiConnected != wifiConnected) {
        wifiConnected = nowWifiConnected;
        dirtyRegions |= DIRTY_STATUS | DIRTY_EYES;
        if (wifiConnected) {
            wifiConnectionFailed = false;
            serverConnectionFailed = false;
            serverAttemptStartedAt = 0;
            Serial.printf("Wi-Fi connected. IP: %s\n", WiFi.localIP().toString().c_str());
            setNotice(String("Wi-Fi connected: ") + WiFi.localIP().toString());
            startNetworkTimeSync();
        } else {
            wifiConnectionFailed = false;
            wifiAttemptStartedAt = now;
            serverConnectionFailed = false;
            authenticated = false;
            partnerOnline = false;
            dirtyRegions |= DIRTY_STATUS | DIRTY_EYES;
            timeSynced = false;
            websocketStarted = false;
            webSocket.disconnect();
            setNotice("Wi-Fi disconnected");
        }
    }

    if (!wifiConnected && wifiAttemptStartedAt != 0 &&
        !wifiConnectionFailed && now - wifiAttemptStartedAt >= kWifiConnectTimeoutMs) {
        wifiConnectionFailed = true;
        dirtyRegions |= DIRTY_STATUS | DIRTY_EYES;
        setNotice("Wi-Fi connection failed - retrying");
    }

    if (wifiConnected && websocketStarted && !authenticated &&
        !serverConnectionFailed && serverAttemptStartedAt != 0 &&
        now - serverAttemptStartedAt >= kServerConnectTimeoutMs) {
        serverConnectionFailed = true;
        dirtyRegions |= DIRTY_STATUS | DIRTY_EYES;
        setNotice("Server connection failed - retrying");
    }

    if (!wifiConnected && now - lastWifiRetryAt >= kWifiRetryIntervalMs) {
        lastWifiRetryAt = now;
        WiFi.reconnect();
    }

    if (wifiConnected && !timeSynced) {
        const time_t nowEpoch = time(nullptr);
        if (nowEpoch > 1700000000) {
            timeSynced = true;
            Serial.printf("System time synchronized: %s", ctime(&nowEpoch));
            setNotice("Clock synchronized - opening secure link");
            startWebSocket();
        } else if (now - ntpRetryAt > 30000) {
            startNetworkTimeSync();
        }
    }

    sendHeartbeatIfDue();
    retryPendingMessageIfDue();
    tickTransientMessageDisplays();
    handleTouch();
    tickEyeAnimation();

    // Recompose the whole scene exactly when the connection screen changes
    // between its left-eyes/right-indicators layout and the normal centred face.
    const bool connectionSetupNow = connectionSetupLayoutActive();
    if (connectionSetupNow != lastConnectionSetupLayout) {
        lastConnectionSetupLayout = connectionSetupNow;
        fullRedrawNeeded = true;
    }

    refreshDirtyRegions();

    delay(5);
}
