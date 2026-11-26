/*
  PROJECT: Memory Wheel - WiFi edition (Arduino UNO R4 WiFi)

  The board creates its OWN WiFi hotspot. Join it with your phone, open the
  address shown on the LCD, type a player name, choose a difficulty and tap Start.
  The LCD greets the player and the game begins. Every game is saved under the
  player's name (last 20 games per player, up to 8 players) and can be viewed
  on the web page (history, charts, leaderboard, CSV download).

  GAME (same as v6b): turn the encoder to the remembered stops, SELECT to confirm.
    START  -> after memorizing the pattern (and "guest" play from the idle screen)
    SELECT -> confirm a stop
    RESET  -> abort the current game (not saved)

  PINS (unchanged):
    Encoder CLK -> 2, DT -> 3
    Buttons: START 4, SELECT 6, RESET 7 (each to GND)
    LEDs: green 8, red 9   Buzzer: 13
    LCD: RS 12, E 11, D4 10, D5 5, D6 A2, D7 A3

  >>> CHANGE THE HOTSPOT NAME / PASSWORD BELOW (password: at least 8 characters)
*/

#include <WiFiS3.h>
#include <LiquidCrystal.h>
#include <EEPROM.h>

// ---------------- WIFI HOTSPOT SETTINGS ----------------
const char* AP_SSID = "MemoryWheel";
const char* AP_PASS = "PalakisButch";

WiFiServer server(80);
bool webReady = false;
char ipStr[16] = "192.168.4.1";
unsigned long lastWebPoll = 0;

// ---------------- PIN CONNECTIONS ----------------
const int ENCODER_A     = 2;   // CLK  (interrupt pin)
const int ENCODER_B     = 3;   // DT   (interrupt pin)
const int START_BUTTON  = 4;
const int SELECT_BUTTON = 6;
const int RESET_BUTTON  = 7;
const int GREEN_LED     = 8;
const int RED_LED       = 9;
const int BUZZER        = 13;

const int LCD_RS = 12;
const int LCD_E  = 11;
const int LCD_D4 = 10;
const int LCD_D5 = 5;
const int LCD_D6 = A2;
const int LCD_D7 = A3;

LiquidCrystal lcd(LCD_RS, LCD_E, LCD_D4, LCD_D5, LCD_D6, LCD_D7);

// ---------------- GAME SETTINGS ----------------
const int TOTAL_POSITIONS = 5;      // wheel positions
const int MAX_SEQ = 10;             // longest sequence any difficulty uses
const int MAX_LIVES = 3;

// Difficulty tables: index 0 = Easy, 1 = Medium, 2 = Hard
const char* DIFF_NAME[3]    = {"Easy", "Medium", "Hard"};
const int DIFF_MIN_LEN[3]   = {2, 4, 6};   // sequence length of level 1
const int DIFF_MAX_LEN[3]   = {4, 6, 8};   // sequence length of level 3 (3 levels in total)
const int DIFF_VALUES[3]    = {3, 5, 5};

const unsigned long INTRO_MS = 2000;

// Encoder counts per wheel position. 4 = one click of a typical KY-040.
const int COUNTS_PER_POSITION = 4;
const int ENCODER_SIGN = 1;                // -1 if clockwise lowers the position

int difficulty = 1;
int sequenceLength = 2;
int memorySequence[MAX_SEQ];
int enteredCount = 0;
int lastShownPosition = 1;
int lastShownDifficulty = -1;
int lives = MAX_LIVES;
int score = 0;

// per-game statistics
int attempts = 0;
int correctCount = 0;
unsigned long totalResponseMs = 0;
unsigned long stepStartMs = 0;
int maxLevelReached = 1;

// player / web request state
int currentPlayer = -1;                    // -1 = guest (not saved)
uint32_t gameStartTime = 0;                // unix seconds sent by the phone (0 = unknown)
bool pendingStart = false;
int pendingPlayer = -1;
int pendingDiff = 1;
uint32_t pendingTime = 0;
uint16_t guestBest[3] = {0, 0, 0};

// last finished game (shown on the web page)
bool lrValid = false;
char lrName[12] = "";
int lrScore = 0, lrAcc = 0, lrLevel = 0, lrWon = 0, lrDiff = 0;
unsigned long lrMs = 0;

// Game states
const int ST_WAIT       = 0;
const int ST_DIFFICULTY = 1;
const int ST_INTRO      = 2;
const int ST_PATTERN    = 3;
const int ST_TEST       = 4;
const int ST_GREET      = 5;
int state = ST_WAIT;
unsigned long stateStartMs = 0;

int waitStage = 0;               // 0 = join the WiFi, 1 = open the web page
bool requestSeen = false;        // a phone has talked to the board
unsigned long waitLastSwap = 0;

// Custom heart character for the lives display
byte heartChar[8] = {
  0b00000, 0b01010, 0b11111, 0b11111, 0b11111, 0b01110, 0b00100, 0b00000
};

// ---------------- ENCODER (quadrature x4) ----------------
volatile long encoderCount = 0;
volatile uint8_t prevAB = 0;

const int8_t QUAD_TABLE[16] = {
   0, -1,  1,  0,
   1,  0,  0, -1,
  -1,  0,  0,  1,
   0,  1, -1,  0
};

void encoderISR() {
  uint8_t ab = (digitalRead(ENCODER_A) << 1) | digitalRead(ENCODER_B);
  encoderCount += ENCODER_SIGN * QUAD_TABLE[(prevAB << 2) | ab];
  prevAB = ab;
}

void setEncoderCount(long value) {
  noInterrupts();
  encoderCount = value;
  interrupts();
}

void clampEncoder() {
  long maxCount = (long)TOTAL_POSITIONS * COUNTS_PER_POSITION - 1;
  noInterrupts();
  if (encoderCount < 0) encoderCount = 0;
  if (encoderCount > maxCount) encoderCount = maxCount;
  interrupts();
}

int readWheelPosition() {
  clampEncoder();
  noInterrupts();
  long c = encoderCount;
  interrupts();
  int pos = (int)(c / COUNTS_PER_POSITION) + 1;
  if (pos < 1) pos = 1;
  if (pos > TOTAL_POSITIONS) pos = TOTAL_POSITIONS;
  return pos;
}

// =====================================================================
//                    PLAYER DATABASE (EEPROM)
// =====================================================================
// Player record (20 bytes): name[11] | count | head | best[3] (uint16) | spare
// Game record (12 bytes):   time(4) | score(2) | acc(1) | avgMs(2) | level(1) | flags(1) | spare
const int MAX_PLAYERS = 8;
const int MAX_GAMES   = 20;
const int PLAYER_BASE = 16;
const int PLAYER_SIZE = 20;
const int GAME_BASE   = 256;
const int GAME_SIZE   = 12;
const uint8_t DB_MAGIC = 0xB2;

// values filled by readGame()
uint32_t gTime = 0;
uint16_t gScore = 0, gMs = 0;
uint8_t gAcc = 0, gLevel = 0, gFlags = 0;

int pAddr(int p) { return PLAYER_BASE + p * PLAYER_SIZE; }
int gAddr(int p, int i) { return GAME_BASE + p * (MAX_GAMES * GAME_SIZE) + i * GAME_SIZE; }

void dbInit() {
  if (EEPROM.read(0) != DB_MAGIC) {
    for (int i = 0; i < MAX_PLAYERS * PLAYER_SIZE; i++) EEPROM.write(PLAYER_BASE + i, 0);
    EEPROM.write(0, DB_MAGIC);
  }
}

bool playerExists(int p) { return EEPROM.read(pAddr(p)) != 0; }

void readName(int p, char* out) {
  for (int i = 0; i < 10; i++) out[i] = (char)EEPROM.read(pAddr(p) + i);
  out[10] = '\0';
}

int playerGameCount(int p) {
  int c = EEPROM.read(pAddr(p) + 11);
  if (c > MAX_GAMES) c = 0;
  return c;
}

uint16_t getBest(int p, int d) {
  uint16_t v;
  EEPROM.get(pAddr(p) + 13 + d * 2, v);
  if (v == 0xFFFF) v = 0;
  return v;
}

bool sameName(const char* a, const char* b) {
  while (*a && *b) {
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
    a++; b++;
  }
  return *a == *b;
}

int findPlayer(const char* name) {
  char n[12];
  for (int p = 0; p < MAX_PLAYERS; p++) {
    if (!playerExists(p)) continue;
    readName(p, n);
    if (sameName(n, name)) return p;
  }
  return -1;
}

int createPlayer(const char* name) {
  for (int p = 0; p < MAX_PLAYERS; p++) {
    if (playerExists(p)) continue;
    int b = pAddr(p);
    for (int i = 0; i < PLAYER_SIZE; i++) EEPROM.write(b + i, 0);
    for (int i = 0; i < 10 && name[i]; i++) EEPROM.write(b + i, (uint8_t)name[i]);
    return p;
  }
  return -1;   // list full
}

void deletePlayer(int p) {
  int b = pAddr(p);
  for (int i = 0; i < PLAYER_SIZE; i++) EEPROM.write(b + i, 0);
}

void saveGame(int p, uint32_t t, uint16_t sc, uint8_t acc, uint16_t avgMs,
              uint8_t level, uint8_t diff, bool won) {
  int base = pAddr(p);
  uint8_t head  = EEPROM.read(base + 12);
  uint8_t count = EEPROM.read(base + 11);
  if (head >= MAX_GAMES) head = 0;
  if (count > MAX_GAMES) count = 0;

  int a = gAddr(p, head);
  EEPROM.put(a, t);
  EEPROM.put(a + 4, sc);
  EEPROM.write(a + 6, acc);
  EEPROM.put(a + 7, avgMs);
  EEPROM.write(a + 9, level);
  EEPROM.write(a + 10, (uint8_t)(diff | (won ? 0x10 : 0)));

  head = (head + 1) % MAX_GAMES;
  if (count < MAX_GAMES) count++;
  EEPROM.write(base + 11, count);
  EEPROM.write(base + 12, head);

  uint16_t best = getBest(p, diff);
  if (sc > best) EEPROM.put(base + 13 + diff * 2, sc);
}

// k = 0 is the newest game
bool readGame(int p, int k) {
  int base = pAddr(p);
  int count = playerGameCount(p);
  if (k >= count) return false;
  int head = EEPROM.read(base + 12);
  if (head >= MAX_GAMES) head = 0;
  int idx = (head - 1 - k + MAX_GAMES * 2) % MAX_GAMES;
  int a = gAddr(p, idx);
  EEPROM.get(a, gTime);
  EEPROM.get(a + 4, gScore);
  gAcc = EEPROM.read(a + 6);
  EEPROM.get(a + 7, gMs);
  gLevel = EEPROM.read(a + 9);
  gFlags = EEPROM.read(a + 10);
  return true;
}

// =====================================================================
//                              LCD HELPERS
// =====================================================================
void showLine(int row, const char* text) {
  char buf[17];
  snprintf(buf, sizeof(buf), "%-16s", text);
  lcd.setCursor(0, row);
  lcd.print(buf);
}

void showScreen(const char* line1, const char* line2) {
  showLine(0, line1);
  showLine(1, line2);
}

void showCentered(int row, const char* text) {
  char buf[17];
  int len = strlen(text);
  if (len > 16) len = 16;
  int pad = (16 - len) / 2;
  int i = 0;
  for (; i < pad; i++) buf[i] = ' ';
  for (int j = 0; j < len; j++) buf[i++] = text[j];
  while (i < 16) buf[i++] = ' ';
  buf[16] = '\0';
  lcd.setCursor(0, row);
  lcd.print(buf);
}

// Label on the left edge, value on the right edge:  "Score     120 pts"
void showLeftRight(int row, const char* left, const char* right) {
  char buf[17];
  for (int i = 0; i < 16; i++) buf[i] = ' ';
  buf[16] = '\0';
  int ll = strlen(left);
  if (ll > 16) ll = 16;
  for (int i = 0; i < ll; i++) buf[i] = left[i];
  int rl = strlen(right);
  if (rl > 16) rl = 16;
  for (int i = 0; i < rl; i++) buf[16 - rl + i] = right[i];
  lcd.setCursor(0, row);
  lcd.print(buf);
}

void drawLives(int row) {
  lcd.setCursor(13, row);
  for (int i = 0; i < MAX_LIVES; i++) {
    if (i < lives) lcd.write((uint8_t)0);
    else lcd.print(' ');
  }
}

void showLineWithLives(int row, const char* text) {
  char buf[14];
  snprintf(buf, sizeof(buf), "%-13s", text);
  lcd.setCursor(0, row);
  lcd.print(buf);
  drawLives(row);
}

// =====================================================================
//                          BUTTON DEBOUNCING
// =====================================================================
const int BTN_START  = 0;
const int BTN_SELECT = 1;
const int BTN_RESET  = 2;

// false = button between pin and GND (internal pull-up)
// true  = button between pin and 5V with external pull-down resistor
const bool BUTTONS_ACTIVE_HIGH = false;
const int PRESSED_LEVEL  = BUTTONS_ACTIVE_HIGH ? HIGH : LOW;
const int RELEASED_LEVEL = BUTTONS_ACTIVE_HIGH ? LOW : HIGH;

const int btnPins[3] = {START_BUTTON, SELECT_BUTTON, RESET_BUTTON};
int btnLastReading[3] = {RELEASED_LEVEL, RELEASED_LEVEL, RELEASED_LEVEL};
int btnStableState[3] = {RELEASED_LEVEL, RELEASED_LEVEL, RELEASED_LEVEL};
unsigned long btnLastChange[3] = {0, 0, 0};

const unsigned long DEBOUNCE_MS = 30;

bool wasPressed(int i) {
  int reading = digitalRead(btnPins[i]);
  unsigned long now = millis();

  if (reading != btnLastReading[i]) {
    btnLastChange[i] = now;
    btnLastReading[i] = reading;
  }

  if (now - btnLastChange[i] >= DEBOUNCE_MS) {
    if (reading != btnStableState[i]) {
      btnStableState[i] = reading;
      if (btnStableState[i] == PRESSED_LEVEL) {
        return true;
      }
    }
  }
  return false;
}

// =====================================================================
//                              WEB PAGE
// =====================================================================
const char PAGE[] = R"HTML(<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Memory Wheel</title>
<style>
:root{--bg:#0f172a;--card:#1e293b;--txt:#e2e8f0;--mut:#94a3b8;--acc:#38bdf8;--ok:#4ade80;--bad:#f87171}
*{box-sizing:border-box}
body{margin:0 auto;max-width:760px;padding:14px;font-family:system-ui,sans-serif;background:var(--bg);color:var(--txt)}
h1{font-size:22px;margin:4px 0 2px}
h2{font-size:13px;margin:0 0 10px;color:var(--mut);text-transform:uppercase;letter-spacing:.07em}
.card{background:var(--card);border-radius:14px;padding:14px;margin-bottom:12px}
.top{display:flex;justify-content:space-between;align-items:baseline;margin-bottom:12px}
input,select,button{font:inherit;padding:11px 12px;border-radius:10px;border:1px solid #334155;background:#0b1220;color:var(--txt)}
button{background:var(--acc);color:#04202e;border:0;font-weight:600;cursor:pointer}
button:disabled{opacity:.4}
button.sec{background:#334155;color:var(--txt)}
button.del{background:var(--bad);color:#2a0606}
.row{display:flex;gap:8px;flex-wrap:wrap}.row>*{flex:1;min-width:110px}
.ok{color:var(--ok)}.bad{color:var(--bad)}.mut{color:var(--mut)}
.grid{display:grid;grid-template-columns:repeat(2,1fr);gap:10px}
.k{font-size:12px;color:var(--mut)}.v{font-size:22px;font-weight:700}
.bar{height:10px;background:#0b1220;border-radius:6px;overflow:hidden;margin:10px 0}
.bar i{display:block;height:100%;background:var(--acc);width:0;transition:width .3s}
.dots{font-size:26px;letter-spacing:8px}
table{width:100%;border-collapse:collapse;font-size:14px}
td,th{padding:8px 4px;text-align:left;border-bottom:1px solid #334155}
th{color:var(--mut);font-weight:500;font-size:12px}
tr.p{cursor:pointer}tr.p:hover{background:#273449}
#msg{min-height:20px;margin-top:8px;font-size:14px}
</style></head><body>
<div class="top"><h1>Memory Wheel</h1><span id="conn" class="mut">connecting…</span></div>

<div class="card"><h2>New game</h2>
<div class="row"><input id="nm" maxlength="10" placeholder="Player name" autocomplete="off">
<select id="df"><option value="0">Easy</option><option value="1" selected>Medium</option><option value="2">Hard</option></select>
<button id="go" onclick="startGame()">Start</button></div>
<div id="msg"></div></div>

<div class="card"><h2>Live</h2>
<div id="phase" style="font-size:18px;font-weight:600">…</div>
<div id="live" style="display:none">
<div class="grid" style="margin-top:10px">
<div><div class="k">Player</div><div class="v" id="pl">-</div></div>
<div><div class="k">Level</div><div class="v" id="lv">-</div></div>
<div><div class="k">Score</div><div class="v" id="sc">-</div></div>
<div><div class="k">Lives</div><div class="v bad" id="li">-</div></div></div>
<div class="bar"><i id="pb"></i></div>
<div class="k" id="stp"></div>
<div class="dots" id="wh"></div></div>
<div id="last" class="mut" style="margin-top:8px"></div></div>

<div class="card"><h2>Players &amp; leaderboard</h2>
<table><thead><tr><th>Name</th><th>Games</th><th>Easy</th><th>Med</th><th>Hard</th></tr></thead><tbody id="pt"></tbody></table>
<div id="pe" class="mut" style="margin-top:6px"></div></div>

<div class="card" id="hc" style="display:none"><h2 id="hn">History</h2>
<div class="k">Score</div><div id="c1"></div>
<div class="k" style="margin-top:8px">Average response time (s)</div><div id="c2"></div>
<table style="margin-top:10px"><thead><tr><th>When</th><th>Mode</th><th>Score</th><th>Acc</th><th>Time</th><th>Lvl</th></tr></thead><tbody id="ht"></tbody></table>
<div class="row" style="margin-top:12px"><a id="csv"><button class="sec" style="width:100%">Download CSV</button></a>
<button class="del" onclick="del()">Delete player</button></div></div>

<script>
const $=i=>document.getElementById(i),DN=['Easy','Medium','Hard'];
let sel=-1,prev='idle';
const J=async u=>(await fetch(u,{cache:'no-store'})).json();
const sec=ms=>(ms/1000).toFixed(1)+'s';
const when=t=>t?new Date(t*1000).toLocaleString():'-';
function say(m,b){const e=$('msg');e.textContent=m;e.className=b?'bad':'ok'}
async function tick(){
 try{const s=await J('/api/state');$('conn').textContent='● connected';$('conn').className='ok';draw(s);
  if(prev!=='idle'&&s.phase==='idle'){loadPlayers();if(sel>=0)loadHist(sel)}
  prev=s.phase}
 catch(e){$('conn').textContent='● offline';$('conn').className='bad'}}
function draw(s){
 const L={idle:'Waiting for a player',choosing:'Player choosing on the board',greet:'Starting…',intro:'Get ready',memorize:'Memorizing the pattern',play:'Playing'};
 $('phase').textContent=L[s.phase]||s.phase;
 const live=s.phase!=='idle'&&s.phase!=='choosing';
 $('live').style.display=live?'block':'none';
 $('go').disabled=!(s.phase==='idle'||s.phase==='choosing');
 if(live){
  $('pl').textContent=s.player;$('lv').textContent=s.level+' of '+s.levels+' ('+DN[s.diff]+')';
  $('sc').textContent=s.score;$('li').textContent='♥'.repeat(s.lives)+'♡'.repeat(3-s.lives);
  $('pb').style.width=(s.steps?Math.round((s.step-1)*100/s.steps):0)+'%';
  $('stp').textContent=s.phase==='play'?'Step '+s.step+' of '+s.steps:'';
  let d='';for(let i=1;i<=5;i++)d+=(s.phase==='play'&&i===s.wheel)?'●':'○';
  $('wh').textContent=s.phase==='play'?d:''}
 const l=s.last;
 $('last').textContent=l.ok?'Last game: '+l.name+' - '+l.score+' pts, '+l.acc+'% accuracy, '+sec(l.ms)+' per step, level '+l.level+' ('+DN[l.diff]+')'+(l.won?' - completed!':''):''}
async function startGame(){
 const n=$('nm').value.trim();if(!n){say('Enter a player name',1);return}
 try{const r=await J('/start?name='+encodeURIComponent(n)+'&d='+$('df').value+'&t='+Math.floor(Date.now()/1000));
  if(r.ok){say('Sent to the board - watch the LCD',0);loadPlayers()}else say(r.err,1)}
 catch(e){say('Could not reach the board',1)}
 tick()}
async function loadPlayers(){
 try{const a=await J('/api/players');const t=$('pt');t.innerHTML='';
  a.sort((x,y)=>Math.max(...y.b)-Math.max(...x.b));
  a.forEach(p=>{const r=document.createElement('tr');r.className='p';
   [p.name,p.games,p.b[0],p.b[1],p.b[2]].forEach(v=>{const c=document.createElement('td');c.textContent=v;r.appendChild(c)});
   r.onclick=()=>{$('nm').value=p.name;loadHist(p.id)};t.appendChild(r)});
  $('pe').textContent=a.length?'Tap a player to see history. Best scores shown.':'No players yet - add one above.'}catch(e){}}
function spark(v,c){
 if(v.length<2)return '<div class="mut">Play 2+ games to see a chart</div>';
 const w=300,h=70,mx=Math.max(...v),mn=Math.min(...v),r=(mx-mn)||1;
 const pts=v.map((x,i)=>(i*(w/(v.length-1))).toFixed(1)+','+(h-8-((x-mn)/r)*(h-16)).toFixed(1)).join(' ');
 return '<svg viewBox="0 0 '+w+' '+h+'" width="100%" height="'+h+'"><polyline fill="none" stroke="'+c+'" stroke-width="2.5" stroke-linejoin="round" points="'+pts+'"/></svg>'}
async function loadHist(id){
 sel=id;
 try{const h=await J('/api/history?p='+id);$('hc').style.display='block';
  $('hn').textContent='History - '+h.name;$('csv').href='/csv?p='+id;
  const g=h.games,t=$('ht');t.innerHTML='';
  g.forEach(x=>{const r=document.createElement('tr');
   [when(x.t),DN[x.d],x.s,x.a+'%',sec(x.ms),x.l].forEach(v=>{const c=document.createElement('td');c.textContent=v;r.appendChild(c)});t.appendChild(r)});
  const o=g.slice().reverse();
  $('c1').innerHTML=spark(o.map(x=>x.s),'#38bdf8');
  $('c2').innerHTML=spark(o.map(x=>x.ms/1000),'#4ade80')}catch(e){}}
async function del(){
 if(sel<0||!confirm('Delete this player and all their games?'))return;
 const r=await J('/delete?p='+sel);
 if(r.ok){$('hc').style.display='none';sel=-1;loadPlayers();say('Player deleted',0)}else say(r.err,1)}
loadPlayers();tick();setInterval(tick,1500);setInterval(loadPlayers,12000);
</script></body></html>)HTML";

// =====================================================================
//                          WEB SERVER
// =====================================================================
void sendText(WiFiClient& c, const char* s) {
  size_t len = strlen(s);
  size_t off = 0;
  while (off < len) {
    size_t n = len - off;
    if (n > 512) n = 512;
    c.write((const uint8_t*)(s + off), n);
    off += n;
  }
}

void sendHead(WiFiClient& c, int code, const char* ctype, const char* extra) {
  char hdr[240];
  const char* status = (code == 200) ? "200 OK" : (code == 204 ? "204 No Content" : "404 Not Found");
  snprintf(hdr, sizeof(hdr),
           "HTTP/1.1 %s\r\nContent-Type: %s\r\nConnection: close\r\nCache-Control: no-store\r\n%s\r\n",
           status, ctype, extra);
  c.print(hdr);
}

void sendJson(WiFiClient& c, const char* body) {
  sendHead(c, 200, "application/json", "");
  sendText(c, body);
}

void urlDecode(const char* src, char* dst, int dstSize) {
  int j = 0;
  for (int i = 0; src[i] && j < dstSize - 1; i++) {
    if (src[i] == '+') {
      dst[j++] = ' ';
    } else if (src[i] == '%' && src[i + 1] && src[i + 2]) {
      char h[3] = {src[i + 1], src[i + 2], 0};
      dst[j++] = (char)strtol(h, NULL, 16);
      i += 2;
    } else {
      dst[j++] = src[i];
    }
  }
  dst[j] = '\0';
}

bool getParam(const char* q, const char* key, char* out, int outSize) {
  int klen = strlen(key);
  const char* p = q;
  while (*p) {
    if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
      p += klen + 1;
      char raw[64];
      int n = 0;
      while (*p && *p != '&' && n < 63) raw[n++] = *p++;
      raw[n] = '\0';
      urlDecode(raw, out, outSize);
      return true;
    }
    while (*p && *p != '&') p++;
    if (*p == '&') p++;
  }
  return false;
}

// Keep letters, digits, space, - and _ ; max 10 chars; returns false if empty
bool cleanName(char* s) {
  char tmp[12];
  int j = 0;
  for (int i = 0; s[i] && j < 10; i++) {
    char c = s[i];
    bool ok = isalnum((unsigned char)c) || c == '_' || c == '-';
    if (ok) {
      tmp[j++] = c;
    } else if (c == ' ' && j > 0 && tmp[j - 1] != ' ') {
      tmp[j++] = ' ';
    }
  }
  while (j > 0 && tmp[j - 1] == ' ') j--;
  tmp[j] = '\0';
  strcpy(s, tmp);
  return j > 0;
}

int levelNumber()  { return sequenceLength - DIFF_MIN_LEN[difficulty] + 1; }
int totalLevels()  { return DIFF_MAX_LEN[difficulty] - DIFF_MIN_LEN[difficulty] + 1; }
int multiplier()   { return difficulty + 1; }

bool inGameState() {
  return state == ST_INTRO || state == ST_PATTERN || state == ST_TEST || state == ST_GREET;
}

void sendState(WiFiClient& c) {
  const char* phase = "idle";
  if (state == ST_DIFFICULTY) phase = "choosing";
  else if (state == ST_GREET) phase = "greet";
  else if (state == ST_INTRO) phase = "intro";
  else if (state == ST_PATTERN) phase = "memorize";
  else if (state == ST_TEST) phase = "play";

  char pname[12];
  pname[0] = '\0';
  if (inGameState()) {
    if (currentPlayer >= 0) readName(currentPlayer, pname);
    else strcpy(pname, "Guest");
  }

  bool g = inGameState();
  char buf[460];
  snprintf(buf, sizeof(buf),
    "{\"phase\":\"%s\",\"player\":\"%s\",\"diff\":%d,\"level\":%d,\"levels\":%d,"
    "\"score\":%d,\"lives\":%d,\"step\":%d,\"steps\":%d,\"wheel\":%d,"
    "\"last\":{\"ok\":%d,\"name\":\"%s\",\"score\":%d,\"acc\":%d,\"ms\":%lu,\"level\":%d,\"won\":%d,\"diff\":%d}}",
    phase, pname, difficulty, g ? levelNumber() : 0, g ? totalLevels() : 0,
    score, lives, (state == ST_TEST) ? enteredCount + 1 : 0, sequenceLength, lastShownPosition,
    lrValid ? 1 : 0, lrName, lrScore, lrAcc, lrMs, lrLevel, lrWon, lrDiff);
  sendJson(c, buf);
}

void sendPlayers(WiFiClient& c) {
  char out[1300];
  int n = 0;
  n += snprintf(out + n, sizeof(out) - n, "[");
  bool first = true;
  char name[12];
  for (int p = 0; p < MAX_PLAYERS; p++) {
    if (!playerExists(p)) continue;
    if (n > (int)sizeof(out) - 200) break;
    readName(p, name);
    if (!first) n += snprintf(out + n, sizeof(out) - n, ",");
    first = false;
    n += snprintf(out + n, sizeof(out) - n,
      "{\"id\":%d,\"name\":\"%s\",\"games\":%d,\"b\":[%u,%u,%u]}",
      p, name, playerGameCount(p),
      (unsigned)getBest(p, 0), (unsigned)getBest(p, 1), (unsigned)getBest(p, 2));
  }
  n += snprintf(out + n, sizeof(out) - n, "]");
  sendJson(c, out);
}

void sendHistory(WiFiClient& c, int p) {
  char out[1900];
  int n = 0;
  char name[12];
  readName(p, name);
  n += snprintf(out + n, sizeof(out) - n, "{\"name\":\"%s\",\"games\":[", name);
  int count = playerGameCount(p);
  for (int k = 0; k < count; k++) {
    if (n > (int)sizeof(out) - 120) break;
    if (!readGame(p, k)) break;
    if (k > 0) n += snprintf(out + n, sizeof(out) - n, ",");
    n += snprintf(out + n, sizeof(out) - n,
      "{\"t\":%lu,\"d\":%d,\"s\":%u,\"a\":%u,\"ms\":%u,\"l\":%u,\"w\":%d}",
      (unsigned long)gTime, (int)(gFlags & 0x0F), (unsigned)gScore, (unsigned)gAcc,
      (unsigned)gMs, (unsigned)gLevel, (gFlags & 0x10) ? 1 : 0);
  }
  n += snprintf(out + n, sizeof(out) - n, "]}");
  sendJson(c, out);
}

void sendCsv(WiFiClient& c, int p) {
  char name[12];
  readName(p, name);
  char extra[80];
  snprintf(extra, sizeof(extra), "Content-Disposition: attachment; filename=\"%s.csv\"\r\n", name);
  sendHead(c, 200, "text/csv", extra);

  char out[1700];
  int n = 0;
  n += snprintf(out + n, sizeof(out) - n,
                "unix_time,difficulty,score,accuracy_percent,avg_response_ms,level_reached,completed\r\n");
  int count = playerGameCount(p);
  for (int k = 0; k < count; k++) {
    if (n > (int)sizeof(out) - 100) break;
    if (!readGame(p, k)) break;
    n += snprintf(out + n, sizeof(out) - n, "%lu,%s,%u,%u,%u,%u,%d\r\n",
                  (unsigned long)gTime, DIFF_NAME[gFlags & 0x03], (unsigned)gScore,
                  (unsigned)gAcc, (unsigned)gMs, (unsigned)gLevel, (gFlags & 0x10) ? 1 : 0);
  }
  sendText(c, out);
}

void handleStart(WiFiClient& c, const char* query) {
  if (state != ST_WAIT && state != ST_DIFFICULTY) {
    sendJson(c, "{\"ok\":false,\"err\":\"A game is already in progress\"}");
    return;
  }
  char nameBuf[24], dBuf[8], tBuf[16];
  if (!getParam(query, "name", nameBuf, sizeof(nameBuf)) || !cleanName(nameBuf)) {
    sendJson(c, "{\"ok\":false,\"err\":\"Please enter a valid name\"}");
    return;
  }
  int d = 1;
  if (getParam(query, "d", dBuf, sizeof(dBuf))) d = atoi(dBuf);
  if (d < 0 || d > 2) d = 1;
  uint32_t t = 0;
  if (getParam(query, "t", tBuf, sizeof(tBuf))) t = (uint32_t)strtoul(tBuf, NULL, 10);

  int p = findPlayer(nameBuf);
  if (p < 0) p = createPlayer(nameBuf);
  if (p < 0) {
    sendJson(c, "{\"ok\":false,\"err\":\"Player list is full (8). Delete a player first.\"}");
    return;
  }
  pendingPlayer = p;
  pendingDiff = d;
  pendingTime = t;
  pendingStart = true;
  sendJson(c, "{\"ok\":true}");
}

void handleDelete(WiFiClient& c, const char* query) {
  char pBuf[8];
  if (state != ST_WAIT) {
    sendJson(c, "{\"ok\":false,\"err\":\"Wait until the game is finished\"}");
    return;
  }
  if (!getParam(query, "p", pBuf, sizeof(pBuf))) {
    sendJson(c, "{\"ok\":false,\"err\":\"No player\"}");
    return;
  }
  int p = atoi(pBuf);
  if (p < 0 || p >= MAX_PLAYERS || !playerExists(p)) {
    sendJson(c, "{\"ok\":false,\"err\":\"Unknown player\"}");
    return;
  }
  deletePlayer(p);
  sendJson(c, "{\"ok\":true}");
}

int playerFromQuery(const char* query) {
  char pBuf[8];
  if (!getParam(query, "p", pBuf, sizeof(pBuf))) return -1;
  int p = atoi(pBuf);
  if (p < 0 || p >= MAX_PLAYERS || !playerExists(p)) return -1;
  return p;
}

void handleClient(WiFiClient& client) {
  char reqLine[150];
  int reqLen = 0;
  bool gotFirst = false;
  bool headersDone = false;
  int lineLen = 0;
  unsigned long t0 = millis();

  while (client.connected() && !headersDone && millis() - t0 < 500) {
    if (!client.available()) { delay(1); continue; }
    char ch = client.read();
    if (ch == '\r') continue;
    if (ch == '\n') {
      if (!gotFirst) gotFirst = true;
      else if (lineLen == 0) headersDone = true;
      lineLen = 0;
    } else {
      if (!gotFirst && reqLen < (int)sizeof(reqLine) - 1) reqLine[reqLen++] = ch;
      lineLen++;
    }
  }
  reqLine[reqLen] = '\0';

  if (strncmp(reqLine, "GET ", 4) != 0) {
    sendHead(client, 404, "text/plain", "");
    client.print("Not found");
    client.stop();
    return;
  }

  requestSeen = true;
  char* path = reqLine + 4;
  char* sp = strchr(path, ' ');
  if (sp) *sp = '\0';
  char* query = strchr(path, '?');
  if (query) { *query = '\0'; query++; }
  else { query = (char*)""; }

  if (strcmp(path, "/") == 0) {
    sendHead(client, 200, "text/html; charset=utf-8", "");
    sendText(client, PAGE);
  } else if (strcmp(path, "/api/state") == 0) {
    sendState(client);
  } else if (strcmp(path, "/api/players") == 0) {
    sendPlayers(client);
  } else if (strcmp(path, "/api/history") == 0) {
    int p = playerFromQuery(query);
    if (p < 0) sendJson(client, "{\"name\":\"?\",\"games\":[]}");
    else sendHistory(client, p);
  } else if (strcmp(path, "/csv") == 0) {
    int p = playerFromQuery(query);
    if (p < 0) { sendHead(client, 404, "text/plain", ""); client.print("Unknown player"); }
    else sendCsv(client, p);
  } else if (strcmp(path, "/start") == 0) {
    handleStart(client, query);
  } else if (strcmp(path, "/delete") == 0) {
    handleDelete(client, query);
  } else if (strcmp(path, "/favicon.ico") == 0) {
    sendHead(client, 204, "text/plain", "");
  } else {
    sendHead(client, 404, "text/plain", "");
    client.print("Not found");
  }

  delay(5);
  client.stop();
}

// Called often: answers at most one browser request each time
void pollWeb() {
  if (!webReady) return;
  unsigned long now = millis();
  if (now - lastWebPoll < 25) return;
  lastWebPoll = now;
  WiFiClient client = server.available();
  if (client) handleClient(client);
}

// delay() replacement that keeps the web page responsive
void waitMs(unsigned long ms) {
  unsigned long s = millis();
  while (millis() - s < ms) {
    pollWeb();
  }
}

void wifiStart() {
  showCentered(0, "Starting WiFi");
  showCentered(1, "please wait...");

  if (WiFi.status() == WL_NO_MODULE) {
    webReady = false;
    return;
  }
  int st = WiFi.beginAP(AP_SSID, AP_PASS);
  if (st != WL_AP_LISTENING) {
    webReady = false;
    return;
  }
  delay(3000);                       // let the hotspot settle
  server.begin();
  IPAddress ip = WiFi.localIP();
  if (ip[0] == 0) {
    strcpy(ipStr, "192.168.4.1");
  } else {
    snprintf(ipStr, sizeof(ipStr), "%d.%d.%d.%d", ip[0], ip[1], ip[2], ip[3]);
  }
  webReady = true;
}

// =====================================================================
//                              FEEDBACK
// =====================================================================
void allFeedbackOff() {
  digitalWrite(GREEN_LED, LOW);
  digitalWrite(RED_LED, LOW);
  noTone(BUZZER);
}

void showTurnScreen() {
  char line1[17];
  snprintf(line1, sizeof(line1), "Step %d/%d", enteredCount + 1, sequenceLength);
  showLineWithLives(0, line1);

  char left[17];
  char right[17];
  snprintf(left, sizeof(left), "Wheel: %d", lastShownPosition);
  snprintf(right, sizeof(right), "%d pts", score);
  showLeftRight(1, left, right);
}

void showLevelDone(int bonus) {
  char right[17];
  snprintf(right, sizeof(right), "+%d pts", bonus);
  digitalWrite(GREEN_LED, HIGH);
  tone(BUZZER, 1200, 250);
  showCentered(0, "LEVEL CLEARED!");
  showLeftRight(1, "Bonus", right);
  waitMs(1500);
  digitalWrite(GREEN_LED, LOW);
}

void showError() {
  digitalWrite(RED_LED, HIGH);
  tone(BUZZER, 300, 500);
  showCentered(0, "WRONG!");
  showCentered(1, "");
  drawLives(0);
  waitMs(1500);
  digitalWrite(RED_LED, LOW);
}

// ---------------- END OF GAME (win or game over) ----------------
void endGame(bool won) {
  int acc = (attempts > 0) ? (correctCount * 100) / attempts : 0;
  unsigned long avgMs = (attempts > 0) ? totalResponseMs / attempts : 0;
  if (avgMs > 65535UL) avgMs = 65535UL;
  int levelReached = won ? totalLevels() : maxLevelReached;

  // best score BEFORE saving this game
  uint16_t best = (currentPlayer >= 0) ? getBest(currentPlayer, difficulty) : guestBest[difficulty];
  bool newBest = (score > (int)best);

  // remember for the web page
  lrValid = true;
  if (currentPlayer >= 0) readName(currentPlayer, lrName); else strcpy(lrName, "Guest");
  lrScore = score; lrAcc = acc; lrMs = avgMs; lrLevel = levelReached;
  lrWon = won ? 1 : 0; lrDiff = difficulty;

  if (currentPlayer >= 0) {
    saveGame(currentPlayer, gameStartTime, (uint16_t)score, (uint8_t)acc, (uint16_t)avgMs,
             (uint8_t)levelReached, (uint8_t)difficulty, won);
  } else if (newBest) {
    guestBest[difficulty] = (uint16_t)score;
  }

  char right[17];
  snprintf(right, sizeof(right), "%d pts", score);

  if (won) {
    showCentered(0, "YOU WIN!");
    showLeftRight(1, "Score", right);
    for (int i = 0; i < 3; i++) {
      digitalWrite(GREEN_LED, HIGH);
      tone(BUZZER, 1000 + i * 300, 200);
      waitMs(300);
      digitalWrite(GREEN_LED, LOW);
      waitMs(100);
    }
    waitMs(1500);
  } else {
    digitalWrite(RED_LED, HIGH);
    tone(BUZZER, 200, 800);
    showCentered(0, "GAME OVER");
    showLeftRight(1, "Score", right);
    waitMs(2000);
    digitalWrite(RED_LED, LOW);
  }

  if (newBest) {
    showCentered(0, "NEW HIGH SCORE!");
    showLeftRight(1, "Score", right);
    tone(BUZZER, 1500, 300);
  } else {
    char bestRight[17];
    snprintf(bestRight, sizeof(bestRight), "%u pts", (unsigned)best);
    showLeftRight(0, "Score", right);
    showLeftRight(1, "Best", bestRight);
  }
  waitMs(3000);
}

// ---------------- WAITING SCREEN (rotates) ----------------
void drawWaitScreen() {
  if (!webReady) {
    showCentered(0, "MEMORY TRAINER");
    showCentered(1, "Press START");
    return;
  }
  if (waitStage == 0) {
    showCentered(0, "Connect to WiFi");
    showCentered(1, AP_SSID);
  } else {
    showCentered(0, "Open in browser");
    showCentered(1, ipStr);
  }
}

// ---------------- STATE CHANGES ----------------
void goTitle() {
  allFeedbackOff();
  currentPlayer = -1;
  state = ST_WAIT;
  requestSeen = false;
  waitStage = (webReady && WiFi.status() == WL_AP_CONNECTED) ? 1 : 0;
  waitLastSwap = millis();
  drawWaitScreen();
}

void goDifficulty() {
  currentPlayer = -1;                 // guest game from the board
  gameStartTime = 0;
  setEncoderCount(0);
  lastShownDifficulty = -1;
  state = ST_DIFFICULTY;
}

void goIntro() {
  enteredCount = 0;
  if (levelNumber() > maxLevelReached) maxLevelReached = levelNumber();

  char line1[17];
  snprintf(line1, sizeof(line1), "LEVEL %d of %d", levelNumber(), totalLevels());
  showLineWithLives(0, line1);

  char right[17];
  snprintf(right, sizeof(right), "%d pts", score);
  showLeftRight(1, "Score", right);

  stateStartMs = millis();
  state = ST_INTRO;
}

void goPattern() {
  for (int i = 0; i < sequenceLength; i++) {
    memorySequence[i] = random(1, DIFF_VALUES[difficulty] + 1);
  }

  char line1[17];
  snprintf(line1, sizeof(line1), "Lvl %d", levelNumber());
  showLineWithLives(0, line1);

  char seq[17];
  int idx = 0;
  bool useSpaces = (sequenceLength <= 8);
  for (int i = 0; i < sequenceLength; i++) {
    seq[idx++] = '0' + memorySequence[i];
    if (useSpaces && i < sequenceLength - 1) seq[idx++] = ' ';
  }
  seq[idx] = '\0';
  showLine(1, seq);

  lcd.setCursor(6, 0);
  lcd.print("START");

  state = ST_PATTERN;
}

void goTest() {
  showScreen("Your turn!", "Turn knob+SELECT");
  waitMs(800);
  setEncoderCount(0);          // wheel always starts at position 1
  lastShownPosition = 1;
  enteredCount = 0;
  state = ST_TEST;
  showTurnScreen();
  stepStartMs = millis();
}

void startNewGame() {
  lives = MAX_LIVES;
  score = 0;
  attempts = 0;
  correctCount = 0;
  totalResponseMs = 0;
  maxLevelReached = 1;
  sequenceLength = DIFF_MIN_LEN[difficulty];
  goIntro();
}

// Game started from the phone: greet the player, then begin
void startFromWeb() {
  currentPlayer = pendingPlayer;
  difficulty = pendingDiff;
  gameStartTime = pendingTime;

  char name[12];
  readName(currentPlayer, name);
  char line2[17];
  snprintf(line2, sizeof(line2), "%s!", name);

  state = ST_GREET;
  showCentered(0, "Hello,");
  showCentered(1, line2);
  tone(BUZZER, 1000, 120);
  waitMs(300);
  tone(BUZZER, 1400, 160);
  waitMs(1700);

  startNewGame();
}

// ---------------- CHECK ANSWER ----------------
void checkAnswer() {
  unsigned long responseMs = millis() - stepStartMs;
  int expectedPosition = memorySequence[enteredCount];
  int actualPosition = readWheelPosition();

  attempts++;
  totalResponseMs += responseMs;

  if (actualPosition != expectedPosition) {
    lives--;
    if (lives <= 0) {
      endGame(false);
      goTitle();
    } else {
      showError();
      goIntro();               // same level, new pattern
    }
    return;
  }

  correctCount++;
  int stepPoints = 10 * multiplier();
  score += stepPoints;
  enteredCount++;

  if (enteredCount == sequenceLength) {
    int bonus = 20 * levelNumber() * multiplier();
    score += bonus;

    if (sequenceLength >= DIFF_MAX_LEN[difficulty]) {
      score += 100 + 50 * lives;       // final level bonus
      endGame(true);
      goTitle();
    } else {
      showLevelDone(bonus);
      sequenceLength++;
      goIntro();                       // next level starts by itself
    }
  } else {
    char gain[17];
    char total[17];
    snprintf(gain, sizeof(gain), "+%d", stepPoints);
    snprintf(total, sizeof(total), "%d pts", score);
    showLeftRight(0, "Correct!", gain);
    showLeftRight(1, "Score", total);
    tone(BUZZER, 1000, 100);
    waitMs(700);
    showTurnScreen();
    stepStartMs = millis();            // time the next step from now
  }
}

// =====================================================================
//                              SETUP / LOOP
// =====================================================================
void setup() {
  Serial.begin(9600);

  lcd.begin(16, 2);
  lcd.createChar(0, heartChar);

  pinMode(ENCODER_A, INPUT_PULLUP);
  pinMode(ENCODER_B, INPUT_PULLUP);
  prevAB = (digitalRead(ENCODER_A) << 1) | digitalRead(ENCODER_B);
  attachInterrupt(digitalPinToInterrupt(ENCODER_A), encoderISR, CHANGE);
  attachInterrupt(digitalPinToInterrupt(ENCODER_B), encoderISR, CHANGE);

  int buttonMode = BUTTONS_ACTIVE_HIGH ? INPUT : INPUT_PULLUP;
  pinMode(START_BUTTON,  buttonMode);
  pinMode(SELECT_BUTTON, buttonMode);
  pinMode(RESET_BUTTON,  buttonMode);

  pinMode(GREEN_LED, OUTPUT);
  pinMode(RED_LED, OUTPUT);
  pinMode(BUZZER, OUTPUT);

  allFeedbackOff();
  randomSeed(analogRead(A0));
  dbInit();

  wifiStart();
  Serial.print("Web page: http://");
  Serial.println(webReady ? ipStr : "(WiFi not available)");

  goTitle();
}

void loop() {
  pollWeb();

  // Read every button once per loop so no press is lost
  bool startPressed  = wasPressed(BTN_START);
  bool selectPressed = wasPressed(BTN_SELECT);
  bool resetPressed  = wasPressed(BTN_RESET);

  // A game requested from the phone
  if (pendingStart && (state == ST_WAIT || state == ST_DIFFICULTY)) {
    pendingStart = false;
    startFromWeb();
    return;
  }

  if (resetPressed) {
    setEncoderCount(0);
    showCentered(0, "GAME RESET");
    showCentered(1, "");
    waitMs(600);
    goTitle();
    return;
  }

  if (state == ST_WAIT) {
    // Stage 0: "Connect to WiFi" until a phone joins (or talks to the board)
    // Stage 1: "Open in browser" + address, stays until Start is pressed on the page
    if (webReady && millis() - waitLastSwap >= 500) {
      waitLastSwap = millis();
      int ns = (requestSeen || WiFi.status() == WL_AP_CONNECTED) ? 1 : 0;
      if (ns != waitStage) {
        waitStage = ns;
        drawWaitScreen();
      }
    }
    if (startPressed) goDifficulty();
    return;
  }

  if (state == ST_DIFFICULTY) {
    int pos = readWheelPosition();
    int d = (pos > 3 ? 3 : pos) - 1;      // wheel 1,2,3+ -> Easy, Medium, Hard
    if (d != lastShownDifficulty) {
      lastShownDifficulty = d;
      char name[17];
      snprintf(name, sizeof(name), "<  %s  >", DIFF_NAME[d]);
      showCentered(0, "Guest game");
      showCentered(1, name);
    }
    if (selectPressed) {
      difficulty = d;
      startNewGame();
    }
    return;
  }

  if (state == ST_INTRO) {
    if (millis() - stateStartMs >= INTRO_MS) goPattern();
    return;
  }

  if (state == ST_PATTERN) {
    if (startPressed) goTest();
    return;
  }

  if (state == ST_TEST) {
    int pos = readWheelPosition();
    if (pos != lastShownPosition) {
      lastShownPosition = pos;
      showTurnScreen();
    }
    if (selectPressed) checkAnswer();
  }
}
