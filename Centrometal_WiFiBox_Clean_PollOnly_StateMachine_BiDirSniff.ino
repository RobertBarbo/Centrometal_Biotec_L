#include <Arduino.h>
#include <HardwareSerial.h>

/*
  Centrometal WiFiBox (clean, poll-only command inject)

  Requirements implemented:
  - State machine + retry (commands are re-sent ONLY on subsequent POLLs if confirm is not observed).
  - Confirmation (PVAL confirm) for PWR 99 and PWR 129.
  - Never sends any command outside of a boiler POLL frame (pktType=0x0B, LEN=3).
  - Clean Serial output: prints only RX JSON (filtered) and TX JSON commands.
    Heartbeat/handshake (poll replies + ACKs + "~" config JSON) are not printed.

  Wiring:
    Serial2 RX = GPIO16 (from boiler TX)
    Serial2 TX = GPIO17 (to boiler RX)
    BAUD 57600, 8N1

  Serial hotkeys:
    1  -> {"PWR 99":1}
    0  -> {"PWR 99":0}
    2  -> {"PWR 129":1}
    3  -> {"PWR 129":0}
    r  -> {"REFRESH":0}
  You can also paste a raw JSON line and press Enter.
*/

#define SERIAL_MAINBOARD_RX 16
#define SERIAL_MAINBOARD_TX 17
#define BAUD_RATE           57600

// ===== Tuning =====
static constexpr uint8_t  CMD_QUEUE_CAPACITY   = 8;
static constexpr uint8_t  CMD_MAX_RETRIES      = 2;     // total sends = 1 + retries
static constexpr uint32_t CMD_CONFIRM_TIMEOUT  = 1500;  // ms until retry/fail (evaluated only on polls)
static constexpr bool     FILTER_TILDE_JSON    = true;  // hide any JSON containing '~'
static constexpr bool     PRINT_DIR_TAGS     = true;  // print direction tags (MB->BOX / BOX->MB)

// Optional: set to 1 if you want minimal status lines (retry/fail/success)
#define PRINT_STATUS 0

#if PRINT_STATUS
  #define STATUSLN(x) Serial.println(x)
#else
  #define STATUSLN(x) do{}while(0)
#endif

// ===== Protocol tables =====
const uint32_t CRC32_TABLE[256] = {
  0x00000000,0x04C11DB7,0x09823B6E,0x0D4326D9,0x130476DC,0x17C56B6B,0x1A864DB2,0x1E475005,
  0x2608EDB8,0x22C9F00F,0x2F8AD6D6,0x2B4BCB61,0x350C9B64,0x31CD86D3,0x3C8EA00A,0x384FBDBD,
  0x4C11DB70,0x48D0C6C7,0x4593E01E,0x4152FDA9,0x5F15ADAC,0x5BD4B01B,0x569796C2,0x52568B75,
  0x6A1936C8,0x6ED82B7F,0x639B0DA6,0x675A1011,0x791D4014,0x7DDC5DA3,0x709F7B7A,0x745E66CD,
  0x9823B6E0,0x9CE2AB57,0x91A18D8E,0x95609039,0x8B27C03C,0x8FE6DD8B,0x82A5FB52,0x8664E6E5,
  0xBE2B5B58,0xBAEA46EF,0xB7A96036,0xB3687D81,0xAD2F2D84,0xA9EE3033,0xA4AD16EA,0xA06C0B5D,
  0xD4326D90,0xD0F37027,0xDDB056FE,0xD9714B49,0xC7361B4C,0xC3F706FB,0xCEB42022,0xCA753D95,
  0xF23A8028,0xF6FB9D9F,0xFBB8BB46,0xFF79A6F1,0xE13EF6F4,0xE5FFEB43,0xE8BCCD9A,0xEC7DD02D,
  0x34867077,0x30476DC0,0x3D044B19,0x39C556AE,0x278206AB,0x23431B1C,0x2E003DC5,0x2AC12072,
  0x128E9DCF,0x164F8078,0x1B0CA6A1,0x1FCDBB16,0x018AEB13,0x054BF6A4,0x0808D07D,0x0CC9CDCA,
  0x7897AB07,0x7C56B6B0,0x71159069,0x75D48DDE,0x6B93DDDB,0x6F52C06C,0x6211E6B5,0x66D0FB02,
  0x5E9F46BF,0x5A5E5B08,0x571D7DD1,0x53DC6066,0x4D9B3063,0x495A2DD4,0x44190B0D,0x40D816BA,
  0xACA5C697,0xA864DB20,0xA527FDF9,0xA1E6E04E,0xBFA1B04B,0xBB60ADFC,0xB6238B25,0xB2E29692,
  0x8AAD2B2F,0x8E6C3698,0x832F1041,0x87EE0DF6,0x99A95DF3,0x9D684044,0x902B669D,0x94EA7B2A,
  0xE0B41DE7,0xE4750050,0xE9362689,0xEDF73B3E,0xF3B06B3B,0xF771768C,0xFA325055,0xFEF34DE2,
  0xC6BCF05F,0xC27DEDE8,0xCF3ECB31,0xCBFFD686,0xD5B88683,0xD1799B34,0xDC3ABDED,0xD8FBA05A,
  0x690CE0EE,0x6DCDFD59,0x608EDB80,0x644FC637,0x7A089632,0x7EC98B85,0x738AAD5C,0x774BB0EB,
  0x4F040D56,0x4BC510E1,0x46863638,0x42472B8F,0x5C007B8A,0x58C1663D,0x558240E4,0x51435D53,
  0x251D3B9E,0x21DC2629,0x2C9F00F0,0x285E1D47,0x36194D42,0x32D850F5,0x3F9B762C,0x3B5A6B9B,
  0x0315D626,0x07D4CB91,0x0A97ED48,0x0E56F0FF,0x1011A0FA,0x14D0BD4D,0x19939B94,0x1D528623,
  0xF12F560E,0xF5EE4BB9,0xF8AD6D60,0xFC6C70D7,0xE22B20D2,0xE6EA3D65,0xEBA91BBC,0xEF68060B,
  0xD727BBB6,0xD3E6A601,0xDEA580D8,0xDA649D6F,0xC423CD6A,0xC0E2D0DD,0xCDA1F604,0xC960EBB3,
  0xBD3E8D7E,0xB9FF90C9,0xB4BCB610,0xB07DABA7,0xAE3AFBA2,0xAAFBE615,0xA7B8C0CC,0xA379DD7B,
  0x9B3660C6,0x9FF77D71,0x92B45BA8,0x9675461F,0x8832161A,0x8CF30BAD,0x81B02D74,0x857130C3,
  0x5D8A9099,0x594B8D2E,0x5408ABF7,0x50C9B640,0x4E8EE645,0x4A4FFBF2,0x470CDD2B,0x43CDC09C,
  0x7B827D21,0x7F436096,0x7200464F,0x76C15BF8,0x68860BFD,0x6C47164A,0x61043093,0x65C52D24,
  0x119B4BE9,0x155A565E,0x18197087,0x1CD86D30,0x029F3D35,0x065E2082,0x0B1D065B,0x0FDC1BEC,
  0x3793A651,0x3352BBE6,0x3E119D3F,0x3AD08088,0x2497D08D,0x2056CD3A,0x2D15EBE3,0x29D4F654,
  0xC5A92679,0xC1683BCE,0xCC2B1D17,0xC8EA00A0,0xD6AD50A5,0xD26C4D12,0xDF2F6BCB,0xDBEE767C,
  0xE3A1CBC1,0xE760D676,0xEA23F0AF,0xEEE2ED18,0xF0A5BD1D,0xF464A0AA,0xF9278673,0xFDE69BC4,
  0x89B8FD09,0x8D79E0BE,0x803AC667,0x84FBDBD0,0x9ABC8BD5,0x9E7D9662,0x933EB0BB,0x97FFAD0C,
  0xAFB010B1,0xAB710D06,0xA6322BDF,0xA2F33668,0xBCB4666D,0xB8757BDA,0xB5365D03,0xB1F740B4
};

const uint8_t CHECKSUM_TABLE[256] = {
  0x00,0x07,0x0E,0x09,0x1C,0x1B,0x12,0x15,0x38,0x3F,0x36,0x31,0x24,0x23,0x2A,0x2D,
  0x70,0x77,0x7E,0x79,0x6C,0x6B,0x62,0x65,0x48,0x4F,0x46,0x41,0x54,0x53,0x5A,0x5D,
  0xE0,0xE7,0xEE,0xE9,0xFC,0xFB,0xF2,0xF5,0xD8,0xDF,0xD6,0xD1,0xC4,0xC3,0xCA,0xCD,
  0x90,0x97,0x9E,0x99,0x8C,0x8B,0x82,0x85,0xA8,0xAF,0xA6,0xA1,0xB4,0xB3,0xBA,0xBD,
  0xC7,0xC0,0xC9,0xCE,0xDB,0xDC,0xD5,0xD2,0xFF,0xF8,0xF1,0xF6,0xE3,0xE4,0xED,0xEA,
  0xB7,0xB0,0xB9,0xBE,0xAB,0xAC,0xA5,0xA2,0x8F,0x88,0x81,0x86,0x93,0x94,0x9D,0x9A,
  0x27,0x20,0x29,0x2E,0x3B,0x3C,0x35,0x32,0x1F,0x18,0x11,0x16,0x03,0x04,0x0D,0x0A,
  0x57,0x50,0x59,0x5E,0x4B,0x4C,0x45,0x42,0x6F,0x68,0x61,0x66,0x73,0x74,0x7D,0x7A,
  0x89,0x8E,0x87,0x80,0x95,0x92,0x9B,0x9C,0xB1,0xB6,0xBF,0xB8,0xAD,0xAA,0xA3,0xA4,
  0xF9,0xFE,0xF7,0xF0,0xE5,0xE2,0xEB,0xEC,0xC1,0xC6,0xCF,0xC8,0xDD,0xDA,0xD3,0xD4,
  0x69,0x6E,0x67,0x60,0x75,0x72,0x7B,0x7C,0x51,0x56,0x5F,0x58,0x4D,0x4A,0x43,0x44,
  0x19,0x1E,0x17,0x10,0x05,0x02,0x0B,0x0C,0x21,0x26,0x2F,0x28,0x3D,0x3A,0x33,0x34,
  0x4E,0x49,0x40,0x47,0x52,0x55,0x5C,0x5B,0x76,0x71,0x78,0x7F,0x6A,0x6D,0x64,0x63,
  0x3E,0x39,0x30,0x37,0x22,0x25,0x2C,0x2B,0x06,0x01,0x08,0x0F,0x1A,0x1D,0x14,0x13,
  0xAE,0xA9,0xA0,0xA7,0xB2,0xB5,0xBC,0xBB,0x96,0x91,0x98,0x9F,0x8A,0x8D,0x84,0x83,
  0xDE,0xD9,0xD0,0xD7,0xC2,0xC5,0xCC,0xCB,0xE6,0xE1,0xE8,0xEF,0xFA,0xFD,0xF4,0xF3
};

static uint32_t calculate_crc32(const uint8_t* data, int len) {
  uint32_t crc = 0xFFFFFFFF;
  for (int i = 0; i < len; i++) {
    uint8_t b = data[i];
    uint8_t rev = 0;
    for (int j = 0; j < 8; j++) { rev = (rev << 1) | (b & 1); b >>= 1; }
    uint8_t top = (crc >> 24) & 0xFF;
    crc = ((crc << 8) & 0xFFFFFFFF) ^ CRC32_TABLE[rev ^ top];
  }
  uint32_t final = 0;
  for (int j = 0; j < 31; j++) {
    uint32_t b = crc & 1;
    crc >>= 1;
    final = (b | final) << 1;
    final &= 0xFFFFFFFF;
  }
  crc &= 1;
  return ~(crc | final) & 0xFFFFFFFF;
}

// ===== Framing RX (BB..EE with AA escape) =====
struct RxState {
  uint8_t buffer[4096];
  int index = 0;
  bool receiving = false;
  bool escapeNext = false;
};
static RxState rx;

// ===== Command queue + state machine =====
enum class CmdKind : uint8_t { RAW=0, PWR99=1, PWR129=2, REFRESH=3 };

struct Cmd {
  CmdKind kind;
  int8_t desired;          // 0/1 for PWR, -1 for REFRESH/RAW
  uint8_t key;             // 99/129 for PWR, 0 otherwise
  char json[220];          // command JSON as ASCII
};

static Cmd queueBuf[CMD_QUEUE_CAPACITY];
static uint8_t qHead = 0, qTail = 0, qCount = 0;

static bool qPush(const Cmd& c) {
  if (qCount >= CMD_QUEUE_CAPACITY) return false;
  queueBuf[qTail] = c;
  qTail = (uint8_t)((qTail + 1) % CMD_QUEUE_CAPACITY);
  qCount++;
  return true;
}
static bool qPop(Cmd& out) {
  if (qCount == 0) return false;
  out = queueBuf[qHead];
  qHead = (uint8_t)((qHead + 1) % CMD_QUEUE_CAPACITY);
  qCount--;
  return true;
}

struct InFlight {
  bool active = false;
  Cmd cmd{};
  uint8_t attempts = 0;        // number of sends already performed
  uint32_t lastSendMs = 0;
};
static InFlight inflight;

// ===== TX buffers (static to keep stack small) =====
static uint8_t txHeader[5 + 220];
static uint8_t txRaw[640];
static uint8_t txFinal[1300];

// ===== JSON utilities =====
static bool extractJson(const uint8_t* payload, int payloadLen, char* out, size_t outSz) {
  int s = -1, e = -1;
  for (int i = 0; i < payloadLen; i++) {
    char c = (char)payload[i];
    if (c == '{' && s < 0) s = i;
    if (c == '}') e = i;
  }
  if (s < 0 || e <= s) return false;
  int n = e - s + 1;
  if (n <= 0) return false;
  if ((size_t)(n + 1) > outSz) n = (int)outSz - 1;
  for (int i = 0; i < n; i++) out[i] = (char)payload[s + i];
  out[n] = 0;
  return true;
}

static bool parseIntAfterKey(const char* json, const char* key, int* outVal) {
  const char* p = strstr(json, key);
  if (!p) return false;
  p = strchr(p, ':');
  if (!p) return false;
  p++; // after ':'
  while (*p == ' ' || *p == '\t') p++;
  bool neg = false;
  if (*p == '-') { neg = true; p++; }
  if (*p < '0' || *p > '9') return false;
  int v = 0;
  while (*p >= '0' && *p <= '9') { v = (v * 10) + (*p - '0'); p++; }
  if (neg) v = -v;
  *outVal = v;
  return true;
}

static bool jsonShouldPrint(const char* json) {
  if (!FILTER_TILDE_JSON) return true;
  return (strchr(json, '~') == nullptr);
}

// ===== TX builder =====
// BOX -> BOILER (unescaped):
//   71 80 LEN CRC32(4)  [pktTypeOut][seqHi][seqLo][1F][39] [payload...]  chkHi/chkLo
static void sendBoxFrame(uint8_t pktTypeOut, uint8_t seqHi, uint8_t seqLo, const uint8_t* payload, int payloadLen) {
  int hLen = 0;
  txHeader[hLen++] = pktTypeOut;
  txHeader[hLen++] = seqHi;
  txHeader[hLen++] = seqLo;
  txHeader[hLen++] = 0x1F;
  txHeader[hLen++] = 0x39;

  for (int i = 0; i < payloadLen && hLen < (int)sizeof(txHeader); i++) {
    txHeader[hLen++] = payload[i];
  }

  const uint8_t LEN = (uint8_t)hLen;
  const uint32_t crc = calculate_crc32(txHeader, hLen);

  int rIdx = 0;
  txRaw[rIdx++] = 0x71;
  txRaw[rIdx++] = 0x80;
  txRaw[rIdx++] = LEN;
  txRaw[rIdx++] = (crc >> 0) & 0xFF;
  txRaw[rIdx++] = (crc >> 8) & 0xFF;
  txRaw[rIdx++] = (crc >> 16) & 0xFF;
  txRaw[rIdx++] = (crc >> 24) & 0xFF;
  for (int i = 0; i < hLen; i++) txRaw[rIdx++] = txHeader[i];

  int fIdx = 0;
  txFinal[fIdx++] = 0xBB;
  uint8_t checksum = CHECKSUM_TABLE[0xBB ^ 0];

  for (int i = 0; i < rIdx; i++) {
    uint8_t b = txRaw[i];
    if (b == 0xBB || b == 0xCC || b == 0xCD || b == 0xEE || b == 0xAA) {
      txFinal[fIdx++] = 0xAA;
      uint8_t escCode = 0;
      if (b==0xBB) escCode=0; else if (b==0xCC) escCode=1; else if (b==0xCD) escCode=2; else if (b==0xEE) escCode=3; else if (b==0xAA) escCode=4;
      txFinal[fIdx++] = escCode;
      checksum = CHECKSUM_TABLE[0xAA ^ checksum];
      checksum = CHECKSUM_TABLE[escCode ^ checksum];
    } else {
      txFinal[fIdx++] = b;
      checksum = CHECKSUM_TABLE[b ^ checksum];
    }
  }

  uint8_t chkHi = (checksum & 0x80) ? 0xCD : 0xCC;
  uint8_t chkLo = checksum & 0x7F;
  txFinal[fIdx++] = chkHi;
  txFinal[fIdx++] = chkLo;
  txFinal[fIdx++] = 0xEE;

  Serial2.write(txFinal, fIdx);
  Serial2.flush();
}

static void sendAck(uint8_t seqHi, uint8_t seqLo) {
  sendBoxFrame(0x0A, seqHi, seqLo, nullptr, 0);
}

static void sendPollReply(uint8_t seqHi, uint8_t seqLo) {
  sendBoxFrame(0x0B, seqHi, seqLo, nullptr, 0);
}

static void sendCommandOnPoll(uint8_t seqHi, uint8_t seqLo, const char* json) {
  const uint8_t* payload = (const uint8_t*)json;
  const int payloadLen = (int)strlen(json);
  sendBoxFrame(0x0B, seqHi, seqLo, payload, payloadLen);

  // Clean TX log
  Serial.print("TX ");
  Serial.println(json);
}

// ===== Confirm logic =====
static bool isConfirmForInFlight(const char* json) {
  if (!inflight.active) return false;

  if (inflight.cmd.kind == CmdKind::PWR99) {
    int v = -999;
    if (parseIntAfterKey(json, "\"PVAL_99_0\"", &v) || parseIntAfterKey(json, "\"K1B_onOff\"", &v)) {
      return (v == inflight.cmd.desired);
    }
    return false;
  }

  if (inflight.cmd.kind == CmdKind::PWR129) {
    int v = -999;
    if (parseIntAfterKey(json, "\"PVAL_129_0\"", &v) || parseIntAfterKey(json, "\"K2B_onOff\"", &v)) {
      return (v == inflight.cmd.desired);
    }
    return false;
  }

  if (inflight.cmd.kind == CmdKind::REFRESH) {
    // confirm on first non-tilde JSON after send
    (void)json;
    return true;
  }

  if (inflight.cmd.kind == CmdKind::RAW) {
    // raw: accept first non-tilde JSON as "response"
    (void)json;
    return true;
  }

  return false;
}

static void markInFlightDone(bool ok) {
  if (!inflight.active) return;

  if (!ok) STATUSLN(String("FAIL ") + inflight.cmd.json);
  else STATUSLN(String("OK ") + inflight.cmd.json);

  inflight.active = false;
  inflight.attempts = 0;
  inflight.lastSendMs = 0;
}

// ===== Incoming frame handler =====
static char jsonBuf[512];

static void handleFrame(const uint8_t* pkt, int len) {
  // Frames are wrapped in BB..EE with AA escaping. After unescape we expect either:
  //  MB -> WiFiBox: 80 71 LEN CRC32(4) [pktType][seqHi][seqLo] [payload...] chk(2)
  //  WiFiBox -> MB: 71 80 LEN CRC32(4) [pktType][seqHi][seqLo][1F][39] [payload...] chk(2)

  if (len < 12) return;

  enum Dir : uint8_t { MB2BOX=0, BOX2MB=1, UNKNOWN=2 };
  Dir dir = UNKNOWN;

  if (pkt[0] == 0x80 && pkt[1] == 0x71) dir = MB2BOX;
  else if (pkt[0] == 0x71 && pkt[1] == 0x80) dir = BOX2MB;
  else return;

  const uint8_t LEN = pkt[2];
  const int minLen = 7 + LEN + 2;       // 2 checksum bytes (CC/CD + lo)
  if (len < minLen) return;

  const uint8_t pktType = pkt[7];
  const uint8_t seqHi   = pkt[8];
  const uint8_t seqLo   = pkt[9];

  const uint8_t* payload = nullptr;
  int payloadLen = 0;

  if (dir == MB2BOX) {
    // header inside LEN is 3 bytes: [pktType][seqHi][seqLo]
    if (LEN < 3) return;
    payload = &pkt[10];
    payloadLen = (int)LEN - 3;
  } else { // BOX2MB
    // header inside LEN is 5 bytes: [pktType][seqHi][seqLo][1F][39]
    if (LEN < 5) return;
    payload = &pkt[12];
    payloadLen = (int)LEN - 5;
  }

  // If JSON exists, optionally print it (clean)
  if (payloadLen > 0 && extractJson(payload, payloadLen, jsonBuf, sizeof(jsonBuf))) {
    const bool printable = jsonShouldPrint(jsonBuf);

    if (printable) {
      if (PRINT_DIR_TAGS) {
        Serial.print(dir == MB2BOX ? "RX(MB->BOX) " : "RX(BOX->MB) ");
      } else {
        Serial.print("RX ");
      }
      Serial.println(jsonBuf);
    }

    // Confirmation check (only meaningful for our injected commands; those are BOX->MB direction too)
    if (inflight.active && printable && isConfirmForInFlight(jsonBuf)) {
      markInFlightDone(true);
    }
  }

  // Only act as WiFiBox (ACK/POLL/Inject) on MB->BOX traffic.
  if (dir != MB2BOX) return;

  // Always ACK data frames
  if (pktType == 0x0A) {
    sendAck(seqHi, seqLo);
    return;
  }

  // POLL frames (LEN == 3) -> either send queued command (or retry) OR send empty poll reply.
  if (pktType == 0x0B && LEN == 3) {
    const uint32_t now = millis();

    // Retry logic (only on poll)
    if (inflight.active) {
      const bool timedOut = (now - inflight.lastSendMs) > CMD_CONFIRM_TIMEOUT;
      if (timedOut) {
        if (inflight.attempts <= (1 + CMD_MAX_RETRIES)) {
          if (inflight.attempts <= CMD_MAX_RETRIES) {
            inflight.attempts++;
            inflight.lastSendMs = now;
            STATUSLN("RETRY " + String(inflight.attempts) + " " + String(inflight.cmd.json));
            sendCommandOnPoll(seqHi, seqLo, inflight.cmd.json);
            return;
          } else {
            markInFlightDone(false);
          }
        } else {
          markInFlightDone(false);
        }
      }
      // still waiting -> send plain poll reply
      sendPollReply(seqHi, seqLo);
      return;
    }

    // If no inflight, pick next queued command
    Cmd next{};
    if (qPop(next)) {
      inflight.active = true;
      inflight.cmd = next;
      inflight.attempts = 1;
      inflight.lastSendMs = now;

      sendCommandOnPoll(seqHi, seqLo, inflight.cmd.json);
      return;
    }

    // Nothing to do -> normal poll reply
    sendPollReply(seqHi, seqLo);
    return;
  }
}

// ===== Byte stream parser =====
static void processByte(uint8_t b, RxState &s) {
  if (b == 0xBB && !s.receiving) { s.receiving = true; s.index = 0; s.escapeNext = false; return; }
  if (b == 0xEE && s.receiving && !s.escapeNext) {
    s.receiving = false;
    handleFrame(s.buffer, s.index);
    return;
  }
  if (!s.receiving) return;

  if (b == 0xAA && !s.escapeNext) { s.escapeNext = true; return; }
  uint8_t val = b;
  if (s.escapeNext) {
    if (b == 0x00) val = 0xBB;
    else if (b == 0x01) val = 0xCC;
    else if (b == 0x02) val = 0xCD;
    else if (b == 0x03) val = 0xEE;
    else if (b == 0x04) val = 0xAA;
    s.escapeNext = false;
  }
  if (s.index < (int)sizeof(s.buffer)) s.buffer[s.index++] = val;
  else s.receiving = false;
}

// ===== Console input (clean) =====
static char lineBuf[256];
static uint16_t lineLen = 0;

static void queueJson(CmdKind kind, uint8_t key, int8_t desired, const char* json) {
  Cmd c{};
  c.kind = kind;
  c.key = key;
  c.desired = desired;
  strncpy(c.json, json, sizeof(c.json) - 1);
  c.json[sizeof(c.json) - 1] = 0;

  if (!qPush(c)) {
    STATUSLN(String("QUEUE_FULL ") + c.json);
  }
}

static void handleCommandLine(const char* s) {
  if (!s || !*s) return;

  if (strcmp(s, "1") == 0) { queueJson(CmdKind::PWR99, 99, 1, "{\"PWR 99\":1}"); return; }
  if (strcmp(s, "0") == 0) { queueJson(CmdKind::PWR99, 99, 0, "{\"PWR 99\":0}"); return; }
  if (strcmp(s, "2") == 0) { queueJson(CmdKind::PWR129, 129, 1, "{\"PWR 129\":1}"); return; }
  if (strcmp(s, "3") == 0) { queueJson(CmdKind::PWR129, 129, 0, "{\"PWR 129\":0}"); return; }
  if (strcmp(s, "r") == 0 || strcmp(s, "R") == 0) { queueJson(CmdKind::REFRESH, 0, -1, "{\"REFRESH\":0}"); return; }

  // Raw JSON
  if (s[0] == '{') {
    queueJson(CmdKind::RAW, 0, -1, s);
    return;
  }
}

static void handleConsoleChar(char c) {
  if (c == '\r') return;

  // single-key quick commands (no echo)
  if (c == '1' || c == '0' || c == '2' || c == '3' || c == 'r' || c == 'R') {
    char tmp[2] = { c, 0 };
    handleCommandLine(tmp);
    return;
  }

  if (c == '\n') {
    lineBuf[lineLen] = 0;
    // trim whitespace ends
    while (lineLen > 0 && (lineBuf[lineLen-1] == ' ' || lineBuf[lineLen-1] == '\t')) {
      lineBuf[lineLen-1] = 0; lineLen--;
    }
    // trim leading spaces
    const char* p = lineBuf;
    while (*p == ' ' || *p == '\t') p++;
    handleCommandLine(p);
    lineLen = 0;
    return;
  }

  if (lineLen < sizeof(lineBuf) - 1) {
    lineBuf[lineLen++] = c;
  }
}

void setup() {
  Serial.begin(115200);
  Serial2.begin(BAUD_RATE, SERIAL_8N1, SERIAL_MAINBOARD_RX, SERIAL_MAINBOARD_TX);

  // Minimal marker only
  Serial.println("READY");
}

void loop() {
  while (Serial.available()) handleConsoleChar((char)Serial.read());
  while (Serial2.available()) processByte(Serial2.read(), rx);
}
