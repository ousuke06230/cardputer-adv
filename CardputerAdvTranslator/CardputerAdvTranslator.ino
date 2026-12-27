#include <M5Cardputer.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <SD.h>
#include <SPI.h>
#include <Preferences.h>
#include "AudioFileSourceBuffer.h"
#include "AudioFileSourceHTTPStream.h"
#include "AudioGeneratorMP3.h"
#include "AudioOutput.h"

class AudioOutputM5Speaker : public AudioOutput {
  public:
    AudioOutputM5Speaker(m5::Speaker_Class* speaker, uint8_t virtual_channel = 0) {
      _speaker = speaker;
      _ch = virtual_channel;
    }
    virtual bool begin() override { return true; }
    virtual bool ConsumeSample(int16_t sample[2]) override {
      if (_tri_buffer_index < 512) {
        _tri_buffer[_tri_buffer_index++] = sample[0];
        _tri_buffer[_tri_buffer_index++] = sample[1];
        return true;
      }
      flush();
      return false;
    }
    virtual void flush() override {
      if (_tri_buffer_index) {
        _speaker->playRaw(_tri_buffer, _tri_buffer_index / 2, hertz, true, 1, _ch);
        _tri_buffer_index = 0;
      }
    }
    virtual bool stop() override {
      flush();
      _speaker->stop(_ch);
      return true;
    }
  private:
    m5::Speaker_Class* _speaker;
    uint8_t _ch;
    int16_t _tri_buffer[512];
    size_t _tri_buffer_index = 0;
};

AudioOutputM5Speaker* out = nullptr;
AudioGeneratorMP3* mp3 = nullptr;
AudioFileSourceHTTPStream* file = nullptr;
AudioFileSourceBuffer* buff = nullptr;
Preferences prefs;

enum AppState { STATE_SELECT_WIFI, STATE_INPUT_PASS, STATE_TRANSLATE };
AppState currentState = STATE_SELECT_WIFI;

int wifiCount = 0;
int selectedWifi = 0;
String groqApiKey = "";
String rawInput = "";
String convertedJa = "";
String lastResult = "";
String lastLang = "ja";
bool enToJa = true;

// 録音設定 (16kHz, 16bit, Mono, 最大4秒 = 128KBでSSLメモリを圧迫しない)
static constexpr size_t SAMPLE_RATE = 16000;
static constexpr size_t MAX_SAMPLES = SAMPLE_RATE * 4;
int16_t* recBuffer = nullptr;

struct RomajiMap { const char* r; const char* h; };
const RomajiMap rMap[] = {
  {"sha","しゃ"},{"shu","しゅ"},{"sho","しょ"},{"cha","ちゃ"},{"chu","ちゅ"},{"cho","ちょ"},
  {"ja","じゃ"},{"ju","じゅ"},{"jo","じょ"},{"kya","きゃ"},{"kyu","きゅ"},{"kyo","きょ"},
  {"nya","にゃ"},{"nyu","にゅ"},{"nyo","にょ"},{"hya","ひゃ"},{"hyu","ひゅ"},{"hyo","ひょ"},
  {"mya","みゃ"},{"myu","みゅ"},{"myo","みょ"},{"rya","りゃ"},{"ryu","りゅ"},{"ryo","りょ"},
  {"gya","ぎゃ"},{"gyu","ぎゅ"},{"gyo","ぎょ"},{"bya","びゃ"},{"byu","びゅ"},{"byo","びょ"},
  {"pya","ぴゃ"},{"pyu","ぴゅ"},{"pyo","ぴょ"},{"shi","し"},{"chi","ち"},{"tsu","つ"},
  {"ka","か"},{"ki","き"},{"ku","く"},{"ke","け"},{"ko","こ"},
  {"sa","さ"},{"su","す"},{"se","せ"},{"so","そ"},
  {"ta","た"},{"te","て"},{"to","と"},
  {"na","な"},{"ni","に"},{"nu","ぬ"},{"ne","ね"},{"no","の"},
  {"ha","は"},{"hi","ひ"},{"fu","ふ"},{"he","へ"},{"ho","ほ"},
  {"ma","ま"},{"mi","み"},{"mu","む"},{"me","め"},{"mo","も"},
  {"ya","や"},{"yu","ゆ"},{"yo","よ"},
  {"ra","ら"},{"ri","り"},{"ru","る"},{"re","れ"},{"ro","ろ"},
  {"wa","わ"},{"wo","を"},{"nn","ん"},
  {"ga","が"},{"gi","ぎ"},{"gu","ぐ"},{"ge","げ"},{"go","ご"},
  {"za","ざ"},{"ji","じ"},{"zu","ず"},{"ze","ぜ"},{"zo","ぞ"},
  {"da","だ"},{"di","ぢ"},{"du","づ"},{"de","で"},{"do","ど"},
  {"ba","ば"},{"bi","び"},{"bu","ぶ"},{"be","べ"},{"bo","ぼ"},
  {"pa","ぱ"},{"pi","ぴ"},{"pu","ぷ"},{"pe","ぺ"},{"po","ぽ"},
  {"a","あ"},{"i","い"},{"u","う"},{"e","え"},{"o","お"},{"-","ー"}
};

String romajiToHiragana(String input) {
  String res = "";
  int i = 0;
  while (i < input.length()) {
    // 1. 「nn」は最優先で「ん」に変換（促音「っ」より先に判定！）
    if (i + 1 < input.length() && input[i] == 'n' && input[i+1] == 'n') {
      res += "ん";
      i += 2;
      continue;
    }
    // 2. 促音（っ）判定（n は除外済み）
    if (i + 1 < input.length() && input[i] == input[i+1] && strchr("kstnhmyrwgzdbp", input[i]) && input[i] != 'n') {
      res += "っ";
      i++;
      continue;
    }
    // 3. 「n」の後ろが子音（a,i,u,e,o,y,n以外）なら「ん」
    if (input[i] == 'n' && i + 1 < input.length() && !strchr("aiueoyn", input[i+1])) {
      res += "ん";
      i++;
      continue;
    }

    bool matched = false;
    for (int len = 3; len >= 1; len--) {
      if (i + len <= input.length()) {
        String sub = input.substring(i, i + len);
        for (auto& m : rMap) {
          if (sub.equals(m.r)) {
            res += m.h;
            i += len;
            matched = true;
            break;
          }
        }
      }
      if (matched) break;
    }
    if (!matched) {
      res += input[i];
      i++;
    }
  }
  return res;
}

String urlEncode(String str) {
  String encoded = "";
  char c, code0, code1;
  for (int i = 0; i < str.length(); i++) {
    c = str.charAt(i);
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') encoded += c;
    else if (c == ' ') encoded += '+';
    else {
      code1 = (c & 0xf) + '0';
      if ((c & 0xf) > 9) code1 = (c & 0xf) - 10 + 'A';
      c = (c >> 4) & 0xf;
      code0 = c + '0';
      if (c > 9) code0 = c - 10 + 'A';
      encoded += '%'; encoded += code0; encoded += code1;
    }
  }
  return encoded;
}

String convertKanji(String hiragana) {
  if (hiragana.length() == 0) return "";
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  String url = "https://www.google.com/transliterate?langpair=ja-Hira|ja&text=" + urlEncode(hiragana);
  if (http.begin(client, url)) {
    if (http.GET() == 200) {
      String payload = http.getString();
      DynamicJsonDocument doc(4096);
      if (!deserializeJson(doc, payload)) {
        String result = "";
        for (JsonArray seg : doc.as<JsonArray>()) {
          result += seg[1][0].as<String>();
        }
        http.end();
        return result;
      }
    }
    http.end();
  }
  return hiragana;
}

String translateText(String text, String sl, String tl) {
  if (text.length() == 0) return "";

  // 1. Google翻訳（HTTP直接アクセスで高速・安定通信）
  {
    HTTPClient http;
    http.setUserAgent("Mozilla/5.0");
    http.setTimeout(8000);
    String url = "http://googleapis.com" + sl + "&tl=" + tl + "&dt=t&q=" + urlEncode(text);
    if (http.begin(url)) {
      int code = http.GET();
      if (code == 200) {
        String payload = http.getString();
        DynamicJsonDocument doc(4096);
        if (!deserializeJson(doc, payload)) {
          String translated = "";
          for (JsonVariant s : doc[0].as<JsonArray>()) {
            translated += s[0].as<String>();
          }
          http.end();
          if (translated.length() > 0) return translated;
        }
      }
      http.end();
    }
  }

  // 2. バックアップ：MyMemory API（Googleが一時ブロックした場合の自動フォールバック）
  {
    HTTPClient http;
    http.setTimeout(8000);
    String url = "http://translated.net" + urlEncode(text) + "&langpair=" + sl + "%7C" + tl;
    if (http.begin(url)) {
      int code = http.GET();
      if (code == 200) {
        String payload = http.getString();
        DynamicJsonDocument doc(4096);
        if (!deserializeJson(doc, payload)) {
          String translated = doc["responseData"]["translatedText"].as<String>();
          http.end();
          if (translated.length() > 0) return translated;
        }
      }
      http.end();
      return "Err HTTP:" + String(code);
    }
  }
  return "Net Err";
}

void speakText(String text, String lang) {
  if (text.length() == 0) return;
  if (mp3 && mp3->isRunning()) mp3->stop();
  delete file; delete buff; delete mp3;
  file = nullptr; buff = nullptr; mp3 = nullptr;

  String url = "http://translate.google.com/translate_tts?ie=UTF-8&client=tw-ob&tl=" + lang + "&q=" + urlEncode(text);
  file = new AudioFileSourceHTTPStream(url.c_str());
  buff = new AudioFileSourceBuffer(file, 2048);
  mp3 = new AudioGeneratorMP3();
  mp3->begin(buff, out);
  while (mp3->isRunning()) {
    if (!mp3->loop()) mp3->stop();
  }
}

// 録音直前にメモリ確保・送信後に即解放してSSL接続を100%成功させる
String transcribeAudio(int16_t* samples, size_t sampleCount, String& detectedLang) {
  if (groqApiKey.length() == 0) return "No groq_key.txt";

  WiFiClientSecure client;
  client.setInsecure();
  client.setHandshakeTimeout(20);
  client.setTimeout(20000);

  if (!client.connect("api.groq.com", 443)) {
    char errBuf[64];
    client.lastError(errBuf, sizeof(errBuf));
    return "SSL Err: " + String(errBuf);
  }

  uint32_t dataSize = sampleCount * 2;
  uint32_t fileSize = dataSize + 36;
  uint8_t wavHeader[44] = {
    'R','I','F','F', (uint8_t)(fileSize), (uint8_t)(fileSize>>8), (uint8_t)(fileSize>>16), (uint8_t)(fileSize>>24),
    'W','A','V','E', 'f','m','t',' ', 16,0,0,0, 1,0, 1,0,
    (uint8_t)(SAMPLE_RATE), (uint8_t)(SAMPLE_RATE>>8), 0,0,
    (uint8_t)(SAMPLE_RATE*2), (uint8_t)((SAMPLE_RATE*2)>>8), 0,0, 2,0, 16,0,
    'd','a','t','a', (uint8_t)(dataSize), (uint8_t)(dataSize>>8), (uint8_t)(dataSize>>16), (uint8_t)(dataSize>>24)
  };

  String boundary = "----CardputerBoundary";
  String head = "--" + boundary + "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"audio.wav\"\r\nContent-Type: audio/wav\r\n\r\n";
  String tail = "\r\n--" + boundary + "\r\nContent-Disposition: form-data; name=\"model\"\r\n\r\nwhisper-large-v3-turbo\r\n" +
                "--" + boundary + "\r\nContent-Disposition: form-data; name=\"response_format\"\r\n\r\nverbose_json\r\n" +
                "--" + boundary + "--\r\n";

  uint32_t totalLen = head.length() + 44 + dataSize + tail.length();

  client.println("POST /openai/v1/audio/transcriptions HTTP/1.1");
  client.println("Host: api.groq.com");
  client.println("Authorization: Bearer " + groqApiKey);
  client.println("Content-Type: multipart/form-data; boundary=" + boundary);
  client.println("Content-Length: " + String(totalLen));
  client.println("Connection: close");
  client.println();
  client.print(head);
  client.write(wavHeader, 44);

  const uint8_t* ptr = (const uint8_t*)samples;
  size_t remaining = dataSize;
  while (remaining > 0) {
    size_t toSend = min((size_t)1024, remaining);
    size_t sent = client.write(ptr, toSend);
    if (sent == 0) break;
    ptr += sent;
    remaining -= sent;
    delay(1);
  }
  client.print(tail);

  unsigned long timeout = millis();
  while (!client.available() && millis() - timeout < 15000) {
    delay(10);
  }
  if (!client.available()) {
    client.stop();
    return "Groq Timeout";
  }

  while (client.connected() || client.available()) {
    String line = client.readStringUntil('\n');
    if (line == "\r") break;
  }
  String response = client.readString();
  client.stop();

  int jsonStart = response.indexOf('{');
  if (jsonStart >= 0) response = response.substring(jsonStart);

  DynamicJsonDocument doc(4096);
  if (!deserializeJson(doc, response)) {
    if (doc.containsKey("error")) {
      return "API: " + doc["error"]["message"].as<String>();
    }
    String lang = doc["language"].as<String>();
    detectedLang = (lang.indexOf("ja") >= 0 || lang.indexOf("Japanese") >= 0) ? "ja" : "en";
    return doc["text"].as<String>();
  }
  return "JSON Parse Err";
}

int displayRot = 0; // 0: キーボードと同じ向き (0, 1, 2, 3 で切替可能)

void ensureLandscape() {
  if (M5Cardputer.Display.getRotation() != displayRot) {
    M5Cardputer.Display.setRotation(displayRot);
  }
}

void drawWifiList() {
  ensureLandscape();
  M5Cardputer.Display.fillScreen(BLACK);
  M5Cardputer.Display.setFont(&fonts::Font0);
  M5Cardputer.Display.setTextSize(1.5);
  M5Cardputer.Display.setTextColor(CYAN, BLACK);
  M5Cardputer.Display.setCursor(5, 5);
  M5Cardputer.Display.println("Select Wi-Fi (Up/Down + Enter):");
  int startIdx = (selectedWifi / 5) * 5;
  for (int i = startIdx; i < min(startIdx + 5, wifiCount); i++) {
    int y = 28 + (i - startIdx) * 20;
    M5Cardputer.Display.setCursor(10, y);
    if (i == selectedWifi) {
      M5Cardputer.Display.setTextColor(BLACK, GREEN);
      M5Cardputer.Display.print("> " + WiFi.SSID(i) + " ");
    } else {
      M5Cardputer.Display.setTextColor(WHITE, BLACK);
      M5Cardputer.Display.print("  " + WiFi.SSID(i));
    }
  }
}

void drawPassInput() {
  ensureLandscape();
  M5Cardputer.Display.fillScreen(BLACK);
  M5Cardputer.Display.setFont(&fonts::Font0);
  M5Cardputer.Display.setTextSize(1.5);
  M5Cardputer.Display.setTextColor(YELLOW, BLACK);
  M5Cardputer.Display.setCursor(5, 10);
  M5Cardputer.Display.println("SSID: " + WiFi.SSID(selectedWifi));
  M5Cardputer.Display.setTextColor(WHITE, BLACK);
  M5Cardputer.Display.setCursor(5, 35);
  M5Cardputer.Display.println("Password (Auto-Saved):");
  M5Cardputer.Display.setCursor(5, 60);
  M5Cardputer.Display.println("> " + rawInput + "_");
}

void drawTranslateScreen(String statusMsg = "") {
  ensureLandscape();
  M5Cardputer.Display.fillScreen(BLACK);
  M5Cardputer.Display.setFont(&fonts::efontJA_16);
  M5Cardputer.Display.setTextSize(1);

  M5Cardputer.Display.fillRect(0, 0, 240, 20, NAVY);
  M5Cardputer.Display.setTextColor(WHITE, NAVY);
  M5Cardputer.Display.setCursor(4, 2);
  M5Cardputer.Display.print(enToJa ? "[EN->JA] G0:音声 Tab:切替" : "[JA->EN] G0:音声 Tab:切替");

  M5Cardputer.Display.setTextColor(GREEN, BLACK);
  M5Cardputer.Display.setCursor(4, 24);
  String dispIn = enToJa ? rawInput : (convertedJa.length() > 0 ? convertedJa : romajiToHiragana(rawInput));
  M5Cardputer.Display.println("In: " + dispIn + "_");

  M5Cardputer.Display.drawLine(0, 48, 240, 48, DARKGREY);
  M5Cardputer.Display.setTextColor(WHITE, BLACK);
  M5Cardputer.Display.setCursor(4, 53);
  if (statusMsg.length() > 0) {
    M5Cardputer.Display.println(statusMsg);
  } else {
    M5Cardputer.Display.println(lastResult);
  }
}

// 保存済みWi-Fiがあれば自動接続を試みる
bool tryAutoConnect() {
  prefs.begin("wifi_cfg", true);
  String savedSsid = prefs.getString("ssid", "");
  String savedPass = prefs.getString("pass", "");
  prefs.end();

  if (savedSsid.length() == 0) return false;

  ensureLandscape();
  M5Cardputer.Display.fillScreen(BLACK);
  M5Cardputer.Display.setFont(&fonts::Font0);
  M5Cardputer.Display.setTextSize(1.5);
  M5Cardputer.Display.setTextColor(CYAN, BLACK);
  M5Cardputer.Display.setCursor(10, 30);
  M5Cardputer.Display.println("Auto Connecting...");
  M5Cardputer.Display.setCursor(10, 55);
  M5Cardputer.Display.println(savedSsid);

  WiFi.begin(savedSsid.c_str(), savedPass.c_str());
  int retry = 0;
  while (WiFi.status() != WL_CONNECTED && retry < 16) {
    delay(500);
    retry++;
  }
  return (WiFi.status() == WL_CONNECTED);
}

void setup() {
  auto cfg = M5.config();
  M5Cardputer.begin(cfg, true);
  M5Cardputer.Display.setRotation(1);
  M5Cardputer.Display.setTextWrap(true);

  M5Cardputer.Speaker.setVolume(220);
  out = new AudioOutputM5Speaker(&M5Cardputer.Speaker, 0);

  SPI.begin(40, 39, 14, 12);
  if (SD.begin(12)) {
    if (SD.exists("/groq_key.txt")) {
      File f = SD.open("/groq_key.txt");
      groqApiKey = f.readStringUntil('\n');
      groqApiKey.trim();
      f.close();
    }
  }

  WiFi.mode(WIFI_STA);

  // 起動時に保存済みWi-Fiへ自動接続（失敗したら一覧選択へ）
  if (tryAutoConnect()) {
    currentState = STATE_TRANSLATE;
    drawTranslateScreen();
    return;
  }

  ensureLandscape();
  M5Cardputer.Display.fillScreen(BLACK);
  M5Cardputer.Display.setTextSize(1.5);
  M5Cardputer.Display.setCursor(10, 50);
  M5Cardputer.Display.println("Scanning Wi-Fi...");
  wifiCount = WiFi.scanNetworks();
  drawWifiList();
}

void loop() {
  M5Cardputer.update();

  // --- 音声入力 (G0長押し) ---
  if (currentState == STATE_TRANSLATE && M5Cardputer.BtnA.wasPressed()) {
    // 録音時だけ動的確保してSSLメモリを確保
    recBuffer = (int16_t*)ps_malloc(MAX_SAMPLES * sizeof(int16_t));
    if (!recBuffer) recBuffer = (int16_t*)malloc(MAX_SAMPLES * sizeof(int16_t));
    if (!recBuffer) {
      lastResult = "Memory Alloc Fail";
      drawTranslateScreen();
      return;
    }

    M5Cardputer.Speaker.end();
    M5Cardputer.Mic.begin();
    drawTranslateScreen("● 録音中... (話してください)");

    size_t recorded = 0;
    while (M5Cardputer.BtnA.isPressed() && recorded < MAX_SAMPLES) {
      M5Cardputer.update();
      size_t chunk = min((size_t)512, MAX_SAMPLES - recorded);
      if (M5Cardputer.Mic.record(&recBuffer[recorded], chunk, SAMPLE_RATE)) {
        recorded += chunk;
      }
    }
    M5Cardputer.Mic.end();
    M5Cardputer.Speaker.begin();

    if (recorded > SAMPLE_RATE / 2) {
      drawTranslateScreen("音声認識中...");
      String detectedLang = "en";
      String recognized = transcribeAudio(recBuffer, recorded, detectedLang);
      free(recBuffer);
      recBuffer = nullptr;

      rawInput = recognized;
      convertedJa = recognized;

      if (recognized.startsWith("SSL ") || recognized.startsWith("Groq ") || recognized.startsWith("API:") || recognized.startsWith("No ") || recognized.startsWith("JSON")) {
        lastResult = recognized;
        drawTranslateScreen();
        return;
      }

      String targetLang = (detectedLang == "ja") ? "en" : "ja";
      drawTranslateScreen("翻訳中...");
      lastResult = translateText(recognized, detectedLang, targetLang);
      lastLang = targetLang;
      drawTranslateScreen();
      speakText(lastResult, lastLang);
    } else {
      free(recBuffer);
      recBuffer = nullptr;
      drawTranslateScreen();
    }
  }

  // --- キーボード操作 ---
  if (M5Cardputer.Keyboard.isChange() && M5Cardputer.Keyboard.isPressed()) {
    Keyboard_Class::KeysState status = M5Cardputer.Keyboard.keysState();

    if (currentState == STATE_SELECT_WIFI) {
      for (auto c : status.word) {
        if (c == ';' || c == 'w') { selectedWifi = (selectedWifi - 1 + wifiCount) % wifiCount; drawWifiList(); }
        else if (c == '.' || c == 's') { selectedWifi = (selectedWifi + 1) % wifiCount; drawWifiList(); }
      }
      if (status.enter) {
        // もし選んだSSIDのパスワードが保存済みなら初期入力欄に入れておく
        prefs.begin("wifi_cfg", true);
        if (prefs.getString("ssid", "") == WiFi.SSID(selectedWifi)) {
          rawInput = prefs.getString("pass", "");
        } else {
          rawInput = "";
        }
        prefs.end();
        currentState = STATE_INPUT_PASS;
        drawPassInput();
      }
    }
    else if (currentState == STATE_INPUT_PASS) {
      for (auto c : status.word) rawInput += c;
      if (status.del && rawInput.length() > 0) rawInput.remove(rawInput.length() - 1);
      if (status.enter) {
        ensureLandscape();
        M5Cardputer.Display.fillScreen(BLACK);
        M5Cardputer.Display.setCursor(10, 50);
        M5Cardputer.Display.println("Connecting...");
        String targetSsid = WiFi.SSID(selectedWifi);
        WiFi.begin(targetSsid.c_str(), rawInput.c_str());
        int retry = 0;
        while (WiFi.status() != WL_CONNECTED && retry < 20) { delay(500); retry++; }
        if (WiFi.status() == WL_CONNECTED) {
          // 接続成功したら本体メモリ(NVS)にSSIDとパスワードを永続保存
          prefs.begin("wifi_cfg", false);
          prefs.putString("ssid", targetSsid);
          prefs.putString("pass", rawInput);
          prefs.end();

          rawInput = "";
          currentState = STATE_TRANSLATE;
          drawTranslateScreen();
        } else {
          M5Cardputer.Display.println("Failed!"); delay(1500);
          currentState = STATE_SELECT_WIFI; drawWifiList();
        }
      } else {
        drawPassInput();
      }
    }
        else if (currentState == STATE_TRANSLATE) {
      // ` (バッククォート) または ~ キーでWi-Fi再選択画面に戻る
      for (auto c : status.word) {
        if (c == '`' || c == '~') {
          WiFi.disconnect();
          wifiCount = WiFi.scanNetworks();
          currentState = STATE_SELECT_WIFI;
          drawWifiList();
          return;
        }
      }
      if (status.tab) {
        enToJa = !enToJa;
        rawInput = ""; convertedJa = "";
        drawTranslateScreen();
        return;
      }
      if (status.space) {
        if (!enToJa && rawInput.length() > 0) {
          drawTranslateScreen("漢字変換中...");
          convertedJa = convertKanji(romajiToHiragana(rawInput));
          drawTranslateScreen();
        } else {
          rawInput += ' ';
          drawTranslateScreen();
        }
        return;
      }
      for (auto c : status.word) {
        if (c == '\\') {
          speakText(lastResult, lastLang);
          return;
        }
        rawInput += c;
        convertedJa = "";
      }
      if (status.del && rawInput.length() > 0) {
        rawInput.remove(rawInput.length() - 1);
        convertedJa = "";
      }
      if (status.enter && rawInput.length() > 0) {
        String textToTranslate = enToJa ? rawInput : (convertedJa.length() > 0 ? convertedJa : romajiToHiragana(rawInput));
        String sl = enToJa ? "en" : "ja";
        String tl = enToJa ? "ja" : "en";
        drawTranslateScreen("翻訳中...");
        lastResult = translateText(textToTranslate, sl, tl);
        lastLang = tl;
        rawInput = ""; convertedJa = "";
        drawTranslateScreen();
        speakText(lastResult, lastLang);
      } else {
        drawTranslateScreen();
      }
    }
  }
}
