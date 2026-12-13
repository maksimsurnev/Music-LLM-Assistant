#define _CRT_SECURE_NO_WARNINGS
#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#ifdef _MSC_VER
#pragma comment(lib, "winhttp.lib")
#endif
#else
#include <cstdio>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <clocale>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

                using namespace std;
namespace fs = std::filesystem;

constexpr int TPQ = 480; // Тиков на четвертную ноту (Standard MIDI)
constexpr int MAX_CORRECTION_RETRIES = 3;
constexpr size_t MIN_DYNAMICS_NOTE_CHARS = 20; // Единый порог длины NOTE в символах UTF-8
constexpr double PI = 3.14159265358979323846;

// --- Основные структуры данных ---
struct TimedToken {
    string symbol;      // Например: "E4", "Am", "K+H", "R", "-"
    int durationTicks = 0;
    string rawText;     // Исходная запись вида "E4:1/4"
};

struct MelodyInput {
    string title;
    string key;           // Например: "Am", "C", "F#m", "Bb"
    int bpm = 120;
    string timeSignature; // "4/4", "3/4", "6/8"
    string genre;
    vector<string> melodyBars;
};

struct Arrangement {
    vector<string> chordsBars;
    vector<string> bassBars;
    vector<string> drumsBars;
    string dynamicsRaw;
    int velocity = 0;     // 40..127
    string articulation;  // legato, staccato, normal, accented
    string dynamicsNote;  // Текстовая рекомендация (от MIN_DYNAMICS_NOTE_CHARS символов UTF-8)
};

enum class ErrorCategory {
    Duration,
    Key,
    Bass,
    BarSync,
    SyntaxOther
};

struct ValidationReport {
    bool melodyValid = true;
    bool hasValidSyntax = true;
    bool isBarCountSynced = true;
    bool areChordsValid = true;
    bool isKeyCompliant = true;
    bool isBassValid = true;
    bool isDrumsValid = true;
    bool isDynamicsValid = true;
    int errDuration = 0;
    int errKey = 0;
    int errBass = 0;
    int errBarSync = 0;
    int errSyntaxOther = 0;
    int errorCount = 0;
    vector<string> messages;
    bool isOk() const { return errorCount == 0; }
};

struct ApiConfig {
    string provider = "openrouter"; // "openrouter", "gemini", "claude", "ollama"
    string model = "google/gemma-4-31b-it:free";
    string apiKey;
    string customHost = "openrouter.ai";
    string customPath = "/api/v1/chat/completions";
    int port = 443;
    bool useHttps = true;
    double temperature = 0.30;
    double topP = 0.90;
    bool sendTopP = true; // Для прямого Anthropic Messages API (claude) автоматически false
    int maxTokens = 640;  // Оптимальный лимит токенов (достаточно для 8 тактов, снижает резерв баланса)
    int pauseMs = 2000;   // Пауза между запросами в пакетном режиме (защита от HTTP 429/402)
};

struct ApiResponse {
    bool ok = false;
    int httpStatus = 0;
    string endpointUrl;
    string requestPayload;
    string text;
    string rawBody;
    string errorMessage;
    long long latencyMs = 0;
};

struct PipelineRunResult {
    bool success = false;
    int totalAttempts = 0;
    int step1Attempts = 0;
    int step2Attempts = 0;
    int step3Attempts = 0;
    int retriedSteps = 0;
    bool passedAfterRetry = false;
    long long totalLatencyMs = 0;
    Arrangement arrangement;
    ValidationReport report;
    string protocolLog;
    string sampleRequestJson;
};

struct ListeningItem {
    string provider;
    string model;
    string mode;
    int testId = 0;
    int run = 0;
    string title;
    string genre;
    string key;
    int bpm = 0;
    string timeSig;
    string midiFile;
    string wavFile;
};

// --- Вспомогательные строковые и UTF-8 функции ---
string trim(const string& str) {
    size_t start = 0;
    while (start < str.size() && isspace(static_cast<unsigned char>(str[start]))) start++;
    size_t end = str.size();
    while (end > start && isspace(static_cast<unsigned char>(str[end - 1]))) end--;
    return str.substr(start, end - start);
}

string toLowerAscii(string s) {
    for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}

// Подсчет числа кодовых точек (символов) UTF-8 вместо числа байт
size_t countUtf8Chars(const string& s) {
    size_t count = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0) != 0x80) count++;
    }
    return count;
}

vector<string> splitBars(const string& line) {
    vector<string> bars;
    stringstream ss(line);
    string segment;
    while (getline(ss, segment, '|')) {
        string cleaned = trim(segment);
        if (!cleaned.empty()) bars.push_back(cleaned);
    }
    return bars;
}

string joinBars(const vector<string>& bars) {
    ostringstream oss;
    oss << "|";
    for (const string& bar : bars) oss << " " << bar << " |";
    return oss.str();
}

bool saveToFile(const string& filename, const string& content) {
    ofstream out(filename, ios::binary);
    if (!out.is_open()) return false;
    out.write(content.data(), static_cast<streamsize>(content.size()));
    return out.good();
}

bool effectiveSendTopP(const ApiConfig& cfg) {
    // Прямой Messages API Anthropic принимает temperature без top_p
    if (cfg.provider == "claude") return false;
    return cfg.sendTopP;
}

string formatLoggedTopP(const ApiConfig& cfg) {
    if (!effectiveSendTopP(cfg)) return "not_sent";
    ostringstream oss;
    oss << fixed << setprecision(2) << cfg.topP;
    return oss.str();
}

string getEndpointUrl(const ApiConfig& cfg) {
    if (cfg.provider == "gemini") {
        return "https://generativelanguage.googleapis.com/v1beta/models/" + cfg.model + ":generateContent";
    }
    if (cfg.provider == "claude") {
        return "https://api.anthropic.com/v1/messages";
    }
    string host = cfg.customHost.empty() ? "openrouter.ai" : cfg.customHost;
    string path = cfg.customPath.empty() ? "/api/v1/chat/completions" : cfg.customPath;
    string scheme = cfg.useHttps ? "https://" : "http://";
    bool defaultPort = (cfg.useHttps && cfg.port == 443) || (!cfg.useHttps && cfg.port == 80);
    return scheme + host + (defaultPort ? "" : (":" + to_string(cfg.port))) + path;
}

// --- Модуль музыкальной теории (тональности, длительности, аккорды, ноты) ---
int timeSignatureToBarTicks(const string& ts) {
    if (ts == "4/4") return 4 * TPQ;       // 1920
    if (ts == "3/4") return 3 * TPQ;       // 1440
    if (ts == "6/8") return 6 * (TPQ / 2); // 1440
    return -1;
}

int parseDurationTicks(const string& durStr) {
    size_t slash = durStr.find('/');
    if (slash == string::npos) return -1;
    string numStr = durStr.substr(0, slash);
    string denStr = durStr.substr(slash + 1);
    if (numStr.empty() || denStr.empty()) return -1;
    for (char c : numStr) if (!isdigit(static_cast<unsigned char>(c))) return -1;
    for (char c : denStr) if (!isdigit(static_cast<unsigned char>(c))) return -1;
    int num = 0, den = 0;
    try {
        num = stoi(numStr);
        den = stoi(denStr);
    }
    catch (...) {
        return -1;
    }
    if (num <= 0 || num > 16) return -1;
    if (den != 1 && den != 2 && den != 4 && den != 8 && den != 16) return -1;
    int wholeTicks = 4 * TPQ; // 1920
    return (wholeTicks / den) * num;
}

bool parseTimedToken(const string& raw, TimedToken& out) {
    size_t colon = raw.find(':');
    if (colon == string::npos || colon == 0 || colon + 1 >= raw.size()) return false;
    string sym = raw.substr(0, colon);
    string dur = raw.substr(colon + 1);
    int ticks = parseDurationTicks(dur);
    if (ticks <= 0) return false;
    out.symbol = sym;
    out.durationTicks = ticks;
    out.rawText = raw;
    return true;
}

int noteNameToPitchClass(const string& noteName) {
    if (noteName.empty() || noteName.size() > 2) return -1;
    int base = -1;
    switch (noteName[0]) {
    case 'C': base = 0; break;
    case 'D': base = 2; break;
    case 'E': base = 4; break;
    case 'F': base = 5; break;
    case 'G': base = 7; break;
    case 'A': base = 9; break;
    case 'B': base = 11; break;
    default: return -1;
    }
    if (noteName.size() == 2) {
        if (noteName[1] == '#') base = (base + 1) % 12;
        else if (noteName[1] == 'b') base = (base + 11) % 12;
        else return -1;
    }
    return base;
}

bool parseNoteWithOctave(const string& sym, int& midiNote, int& octaveOut, int& pitchClassOut) {
    if (sym.size() < 2 || sym.size() > 3) return false;
    char octChar = sym.back();
    if (!isdigit(static_cast<unsigned char>(octChar))) return false;
    int octave = octChar - '0';
    if (octave < 0 || octave > 8) return false;
    string namePart = sym.substr(0, sym.size() - 1);
    int pc = noteNameToPitchClass(namePart);
    if (pc < 0) return false;
    midiNote = (octave + 1) * 12 + pc;
    if (midiNote < 0 || midiNote > 127) return false;
    octaveOut = octave;
    pitchClassOut = pc;
    return true;
}

bool parseKeySignature(const string& key, int& tonicPc, bool& isMinor) {
    if (key.empty() || key.size() > 3) return false;
    isMinor = false;
    string rootPart = key;
    if (rootPart.back() == 'm') {
        isMinor = true;
        rootPart.pop_back();
    }
    int pc = noteNameToPitchClass(rootPart);
    if (pc < 0) return false;
    tonicPc = pc;
    return true;
}

set<int> getScalePitchClasses(const string& key, bool includeHarmonicSeventh = false) {
    int tonic = 0;
    bool isMinor = false;
    set<int> scale;
    if (!parseKeySignature(key, tonic, isMinor)) return scale;
    vector<int> intervals = isMinor
        ? vector<int>{0, 2, 3, 5, 7, 8, 10}
    : vector<int>{ 0, 2, 4, 5, 7, 9, 11 };
    for (int iv : intervals) scale.insert((tonic + iv) % 12);
    if (isMinor && includeHarmonicSeventh) scale.insert((tonic + 11) % 12);
    return scale;
}

bool parseChordSymbol(const string& chord, int& rootPc, vector<int>& chordPcs, bool& isRest) {
    isRest = false;
    chordPcs.clear();
    if (chord.empty()) return false;
    if (chord == "-" || chord == "N.C." || chord == "R") {
        isRest = true;
        return true;
    }
    size_t slashPos = chord.find('/');
    string mainPart = (slashPos == string::npos) ? chord : chord.substr(0, slashPos);
    string bassPart = (slashPos == string::npos) ? "" : chord.substr(slashPos + 1);
    if (mainPart.empty()) return false;
    size_t idx = 1;
    if (idx < mainPart.size() && (mainPart[idx] == '#' || mainPart[idx] == 'b')) idx++;
    rootPc = noteNameToPitchClass(mainPart.substr(0, idx));
    if (rootPc < 0) return false;
    string suffix = mainPart.substr(idx);

    static const map<string, vector<int>> chordIntervals = {
        { "",{ 0, 4, 7 } },{ "maj",{ 0, 4, 7 } },{ "m",{ 0, 3, 7 } },{ "min",{ 0, 3, 7 } },
        { "dim",{ 0, 3, 6 } },{ "aug",{ 0, 4, 8 } },{ "sus2",{ 0, 2, 7 } },{ "sus4",{ 0, 5, 7 } },
        { "5",{ 0, 7 } },{ "6",{ 0, 4, 7, 9 } },{ "m6",{ 0, 3, 7, 9 } },{ "7",{ 0, 4, 7, 10 } },
        { "m7",{ 0, 3, 7, 10 } },{ "maj7",{ 0, 4, 7, 11 } },{ "dim7",{ 0, 3, 6, 9 } },
        { "m7b5",{ 0, 3, 6, 10 } },{ "add9",{ 0, 4, 7, 2 } },{ "9",{ 0, 4, 7, 10, 2 } },
        { "m9",{ 0, 3, 7, 10, 2 } },{ "maj9",{ 0, 4, 7, 11, 2 } }
    };
    auto it = chordIntervals.find(suffix);
    if (it == chordIntervals.end()) return false;
    for (int iv : it->second) chordPcs.push_back((rootPc + iv) % 12);

    if (slashPos != string::npos) {
        int slashBassPc = noteNameToPitchClass(bassPart);
        if (slashBassPc < 0) return false;
        if (find(chordPcs.begin(), chordPcs.end(), slashBassPc) == chordPcs.end()) {
            chordPcs.push_back(slashBassPc);
        }
    }
    return true;
}

bool isChordInKey(const string& chordSymbol, const string& key) {
    int rootPc = 0;
    vector<int> pcs;
    bool isRest = false;
    if (!parseChordSymbol(chordSymbol, rootPc, pcs, isRest)) return false;
    if (isRest) return true;
    int tonic = 0;
    bool isMinor = false;
    if (!parseKeySignature(key, tonic, isMinor)) return false;
    bool isDominantInMinor = isMinor && (rootPc == (tonic + 7) % 12 || rootPc == (tonic + 11) % 12);
    set<int> allowedScale = getScalePitchClasses(key, isDominantInMinor);
    for (int pc : pcs) {
        if (allowedScale.find(pc) == allowedScale.end()) return false;
    }
    return true;
}

bool parseDrumSymbol(const string& sym, vector<int>& drumMidiNotes) {
    drumMidiNotes.clear();
    if (sym.empty()) return false;
    if (sym == "-" || sym == "R") return true;
    static const map<string, int> drumMap = {
        { "K", 36 },{ "S", 38 },{ "H", 42 },{ "O", 46 },{ "C", 49 },{ "T", 45 }
    };
    stringstream ss(sym);
    string part;
    while (getline(ss, part, '+')) {
        auto it = drumMap.find(part);
        if (it == drumMap.end()) return false;
        drumMidiNotes.push_back(it->second);
    }
    return !drumMidiNotes.empty();
}

// --- Многоуровневый музыкально-теоретический валидатор ---
void addErr(ValidationReport& r, bool& flag, ErrorCategory cat, const string& msg) {
    flag = false;
    r.errorCount++;
    switch (cat) {
    case ErrorCategory::Duration:    r.errDuration++; break;
    case ErrorCategory::Key:         r.errKey++; break;
    case ErrorCategory::Bass:        r.errBass++; break;
    case ErrorCategory::BarSync:     r.errBarSync++; break;
    case ErrorCategory::SyntaxOther: r.errSyntaxOther++; break;
    }
    r.messages.push_back(msg);
}

ValidationReport validateMelody(const MelodyInput& input) {
    ValidationReport r;
    int barTicks = timeSignatureToBarTicks(input.timeSignature);
    if (barTicks <= 0) {
        addErr(r, r.melodyValid, ErrorCategory::SyntaxOther,
            "Неподдерживаемый музыкальный размер: " + input.timeSignature);
        return r;
    }
    if (input.melodyBars.size() < 2 || input.melodyBars.size() > 16) {
        addErr(r, r.melodyValid, ErrorCategory::BarSync,
            "Число тактов мелодии должно быть от 2 до 16.");
        return r;
    }
    set<int> scale = getScalePitchClasses(input.key, true);
    if (scale.empty()) {
        addErr(r, r.melodyValid, ErrorCategory::Key,
            "Некорректная тональность: " + input.key);
        return r;
    }
    for (size_t i = 0; i < input.melodyBars.size(); ++i) {
        istringstream bs(input.melodyBars[i]);
        string tok;
        int sumTicks = 0, count = 0;
        while (bs >> tok) {
            count++;
            TimedToken tt;
            if (!parseTimedToken(tok, tt)) {
                addErr(r, r.melodyValid, ErrorCategory::SyntaxOther,
                    "Мелодия, такт " + to_string(i + 1) + ": неверный формат токена '" + tok + "' (ожидается НОТА:ДЛИТ).");
                continue;
            }
            sumTicks += tt.durationTicks;
            if (tt.symbol != "R" && tt.symbol != "-") {
                int midi = 0, oct = 0, pc = 0;
                if (!parseNoteWithOctave(tt.symbol, midi, oct, pc)) {
                    addErr(r, r.melodyValid, ErrorCategory::SyntaxOther,
                        "Мелодия, такт " + to_string(i + 1) + ": некорректная нота '" + tt.symbol + "'.");
                }
                else if (scale.find(pc) == scale.end()) {
                    addErr(r, r.isKeyCompliant, ErrorCategory::Key,
                        "Мелодия, такт " + to_string(i + 1) + ": нота '" + tt.symbol + "' не принадлежит тональности " + input.key + ".");
                    r.melodyValid = false;
                }
            }
        }
        if (count == 0 || sumTicks != barTicks) {
            addErr(r, r.melodyValid, ErrorCategory::Duration,
                "Мелодия, такт " + to_string(i + 1) + ": сумма длительностей (" + to_string(sumTicks) +
                ") не равна размеру " + input.timeSignature + " (" + to_string(barTicks) + ").");
        }
    }
    return r;
}

ValidationReport validateStep1Chords(const MelodyInput& input, const Arrangement& arr) {
    ValidationReport r;
    int barTicks = timeSignatureToBarTicks(input.timeSignature);
    size_t expectedBars = input.melodyBars.size();
    if (arr.chordsBars.empty()) {
        addErr(r, r.hasValidSyntax, ErrorCategory::SyntaxOther,
            "Шаг 1: не найдена строка аккордов (метка CHORDS:).");
        return r;
    }
    if (arr.chordsBars.size() != expectedBars) {
        addErr(r, r.isBarCountSynced, ErrorCategory::BarSync,
            "Шаг 1: рассинхронизация тактов в CHORDS - ожидалось " +
            to_string(expectedBars) + ", получено " + to_string(arr.chordsBars.size()) + ".");
    }
    for (size_t i = 0; i < arr.chordsBars.size(); ++i) {
        istringstream bs(arr.chordsBars[i]);
        string tok;
        int sumTicks = 0, count = 0;
        while (bs >> tok) {
            count++;
            TimedToken tt;
            if (!parseTimedToken(tok, tt)) {
                addErr(r, r.areChordsValid, ErrorCategory::SyntaxOther,
                    "Шаг 1, такт " + to_string(i + 1) + ": отсутствует корректная длительность в '" + tok + "'.");
                continue;
            }
            sumTicks += tt.durationTicks;
            int rootPc = 0;
            vector<int> pcs;
            bool isRest = false;
            if (!parseChordSymbol(tt.symbol, rootPc, pcs, isRest)) {
                addErr(r, r.areChordsValid, ErrorCategory::SyntaxOther,
                    "Шаг 1, такт " + to_string(i + 1) + ": некорректный аккорд '" + tt.symbol + "'.");
            }
            else if (!isRest && !isChordInKey(tt.symbol, input.key)) {
                addErr(r, r.isKeyCompliant, ErrorCategory::Key,
                    "Шаг 1, такт " + to_string(i + 1) + ": аккорд '" + tt.symbol + "' не соответствует тональности " + input.key + ".");
            }
        }
        if (count == 0 || sumTicks != barTicks) {
            addErr(r, r.areChordsValid, ErrorCategory::Duration,
                "Шаг 1, такт " + to_string(i + 1) + ": сумма длительностей аккордов (" +
                to_string(sumTicks) + ") не равна размеру " + input.timeSignature + " (" + to_string(barTicks) + ").");
        }
    }
    return r;
}

string findActiveChordAtTick(const string& chordBarStr, int targetTick) {
    istringstream bs(chordBarStr);
    string tok, lastValid;
    int cur = 0;
    while (bs >> tok) {
        TimedToken tt;
        if (!parseTimedToken(tok, tt)) continue;
        lastValid = tt.symbol;
        if (targetTick >= cur && targetTick < cur + tt.durationTicks) return tt.symbol;
        cur += tt.durationTicks;
    }
    return lastValid;
}

ValidationReport validateStep2Rhythm(const MelodyInput& input, const Arrangement& arr) {
    ValidationReport r;
    int barTicks = timeSignatureToBarTicks(input.timeSignature);
    size_t expectedBars = input.melodyBars.size();
    set<int> scaleWithHarm = getScalePitchClasses(input.key, true);

    if (arr.bassBars.empty()) {
        addErr(r, r.hasValidSyntax, ErrorCategory::SyntaxOther,
            "Шаг 2: не найдена строка баса (метка BASS:).");
        r.isBassValid = false;
    }
    else {
        if (arr.bassBars.size() != expectedBars) {
            addErr(r, r.isBarCountSynced, ErrorCategory::BarSync,
                "Шаг 2: рассинхронизация тактов в BASS - ожидалось " +
                to_string(expectedBars) + ", получено " + to_string(arr.bassBars.size()) + ".");
            r.isBassValid = false;
        }
        int totalBassNotes = 0;
        for (size_t i = 0; i < arr.bassBars.size(); ++i) {
            istringstream bs(arr.bassBars[i]);
            string tok;
            int sumTicks = 0;
            bool checkedStrongBeat = false;
            while (bs >> tok) {
                TimedToken tt;
                if (!parseTimedToken(tok, tt)) {
                    addErr(r, r.isBassValid, ErrorCategory::SyntaxOther,
                        "Шаг 2 (BASS), такт " + to_string(i + 1) + ": неверный формат токена '" + tok + "'.");
                    continue;
                }
                int eventStartTick = sumTicks;
                sumTicks += tt.durationTicks;
                if (tt.symbol == "R" || tt.symbol == "-") continue;
                int midi = 0, oct = 0, pc = 0;
                if (!parseNoteWithOctave(tt.symbol, midi, oct, pc)) {
                    addErr(r, r.isBassValid, ErrorCategory::SyntaxOther,
                        "Шаг 2 (BASS), такт " + to_string(i + 1) + ": некорректная нота баса '" + tt.symbol + "'.");
                    continue;
                }
                totalBassNotes++;
                if (oct < 1 || oct > 4) {
                    addErr(r, r.isBassValid, ErrorCategory::Bass,
                        "Шаг 2 (BASS), такт " + to_string(i + 1) + ": нота '" + tt.symbol + "' выходит за басовый диапазон (октавы 1-4).");
                }
                if (scaleWithHarm.find(pc) == scaleWithHarm.end()) {
                    addErr(r, r.isKeyCompliant, ErrorCategory::Key,
                        "Шаг 2 (BASS), такт " + to_string(i + 1) + ": басовая нота '" + tt.symbol + "' не принадлежит тональности " + input.key + ".");
                    r.isBassValid = false;
                }
                if (!checkedStrongBeat && i < arr.chordsBars.size()) {
                    checkedStrongBeat = true;
                    string activeChord = findActiveChordAtTick(arr.chordsBars[i], eventStartTick);
                    int cRoot = 0;
                    vector<int> cPcs;
                    bool cRest = false;
                    if (parseChordSymbol(activeChord, cRoot, cPcs, cRest) && !cRest) {
                        if (find(cPcs.begin(), cPcs.end(), pc) == cPcs.end()) {
                            addErr(r, r.isBassValid, ErrorCategory::Bass,
                                "Шаг 2 (BASS), такт " + to_string(i + 1) + ": опорная нота баса '" + tt.symbol +
                                "' не входит в состав аккорда '" + activeChord + "'.");
                        }
                    }
                }
            }
            if (sumTicks != barTicks) {
                addErr(r, r.isBassValid, ErrorCategory::Duration,
                    "Шаг 2 (BASS), такт " + to_string(i + 1) + ": сумма длительностей (" +
                    to_string(sumTicks) + ") не равна размеру " + input.timeSignature + " (" + to_string(barTicks) + ").");
            }
        }
        if (totalBassNotes == 0) {
            addErr(r, r.isBassValid, ErrorCategory::Bass,
                "Шаг 2 (BASS): партия баса не содержит ни одной звучащей ноты.");
        }
    }

    if (arr.drumsBars.empty()) {
        addErr(r, r.hasValidSyntax, ErrorCategory::SyntaxOther,
            "Шаг 2: не найдена строка ударных (метка DRUMS:).");
        r.isDrumsValid = false;
    }
    else {
        if (arr.drumsBars.size() != expectedBars) {
            addErr(r, r.isBarCountSynced, ErrorCategory::BarSync,
                "Шаг 2: рассинхронизация тактов в DRUMS - ожидалось " +
                to_string(expectedBars) + ", получено " + to_string(arr.drumsBars.size()) + ".");
            r.isDrumsValid = false;
        }
        int totalDrumHits = 0;
        for (size_t i = 0; i < arr.drumsBars.size(); ++i) {
            istringstream bs(arr.drumsBars[i]);
            string tok;
            int sumTicks = 0;
            while (bs >> tok) {
                TimedToken tt;
                if (!parseTimedToken(tok, tt)) {
                    addErr(r, r.isDrumsValid, ErrorCategory::SyntaxOther,
                        "Шаг 2 (DRUMS), такт " + to_string(i + 1) + ": неверный формат токена '" + tok + "'.");
                    continue;
                }
                sumTicks += tt.durationTicks;
                vector<int> hits;
                if (!parseDrumSymbol(tt.symbol, hits)) {
                    addErr(r, r.isDrumsValid, ErrorCategory::SyntaxOther,
                        "Шаг 2 (DRUMS), такт " + to_string(i + 1) + ": недопустимое обозначение ударных '" + tt.symbol + "' (разрешены K, S, H, O, C, T, -).");
                }
                else if (!hits.empty()) {
                    totalDrumHits += static_cast<int>(hits.size());
                }
            }
            if (sumTicks != barTicks) {
                addErr(r, r.isDrumsValid, ErrorCategory::Duration,
                    "Шаг 2 (DRUMS), такт " + to_string(i + 1) + ": сумма длительностей (" +
                    to_string(sumTicks) + ") не равна размеру " + input.timeSignature + " (" + to_string(barTicks) + ").");
            }
        }
        if (totalDrumHits == 0) {
            addErr(r, r.isDrumsValid, ErrorCategory::SyntaxOther,
                "Шаг 2 (DRUMS): партия ударных не содержит ни одного удара.");
        }
    }
    return r;
}

void parseDynamicsField(const string& raw, Arrangement& arr) {
    arr.dynamicsRaw = trim(raw);
    arr.velocity = 0;
    arr.articulation.clear();
    arr.dynamicsNote.clear();
    if (arr.dynamicsRaw.empty()) return;
    stringstream ss(arr.dynamicsRaw);
    string part;
    while (getline(ss, part, ';')) {
        string p = trim(part);
        size_t eq = p.find('=');
        if (eq == string::npos) continue;
        string k = toLowerAscii(trim(p.substr(0, eq)));
        string v = trim(p.substr(eq + 1));
        if (k == "velocity") {
            try { arr.velocity = stoi(v); }
            catch (...) { arr.velocity = 0; }
        }
        else if (k == "articulation") {
            arr.articulation = toLowerAscii(v);
        }
        else if (k == "note") {
            arr.dynamicsNote = v;
        }
    }
}

ValidationReport validateStep3Dynamics(const Arrangement& arr) {
    ValidationReport r;
    if (arr.dynamicsRaw.empty()) {
        addErr(r, r.isDynamicsValid, ErrorCategory::SyntaxOther,
            "Шаг 3: отсутствует строка параметров исполнения (метка DYNAMICS:).");
        r.hasValidSyntax = false;
        return r;
    }
    if (arr.velocity < 40 || arr.velocity > 127) {
        addErr(r, r.isDynamicsValid, ErrorCategory::SyntaxOther,
            "Шаг 3 (DYNAMICS): параметр VELOCITY должен быть от 40 до 127 (получено: " + to_string(arr.velocity) + ").");
    }
    if (arr.articulation != "legato" && arr.articulation != "staccato" &&
        arr.articulation != "normal" && arr.articulation != "accented") {
        addErr(r, r.isDynamicsValid, ErrorCategory::SyntaxOther,
            "Шаг 3 (DYNAMICS): ARTICULATION должен быть одним из {legato, staccato, normal, accented}.");
    }
    size_t noteChars = countUtf8Chars(arr.dynamicsNote);
    if (noteChars < MIN_DYNAMICS_NOTE_CHARS) {
        addErr(r, r.isDynamicsValid, ErrorCategory::SyntaxOther,
            "Шаг 3 (DYNAMICS): поле NOTE отсутствует или короче " +
            to_string(MIN_DYNAMICS_NOTE_CHARS) + " символов (получено символов UTF-8: " +
            to_string(noteChars) + ", байт: " + to_string(arr.dynamicsNote.size()) + ").");
    }
    return r;
}

ValidationReport validateArrangement(const MelodyInput& input, const Arrangement& arr) {
    ValidationReport total;
    auto merge = [&](const ValidationReport& sub) {
        total.melodyValid = total.melodyValid && sub.melodyValid;
        total.hasValidSyntax = total.hasValidSyntax && sub.hasValidSyntax;
        total.isBarCountSynced = total.isBarCountSynced && sub.isBarCountSynced;
        total.areChordsValid = total.areChordsValid && sub.areChordsValid;
        total.isKeyCompliant = total.isKeyCompliant && sub.isKeyCompliant;
        total.isBassValid = total.isBassValid && sub.isBassValid;
        total.isDrumsValid = total.isDrumsValid && sub.isDrumsValid;
        total.isDynamicsValid = total.isDynamicsValid && sub.isDynamicsValid;
        total.errDuration += sub.errDuration;
        total.errKey += sub.errKey;
        total.errBass += sub.errBass;
        total.errBarSync += sub.errBarSync;
        total.errSyntaxOther += sub.errSyntaxOther;
        total.errorCount += sub.errorCount;
        for (const string& m : sub.messages) total.messages.push_back(m);
        };
    merge(validateMelody(input));
    merge(validateStep1Chords(input, arr));
    merge(validateStep2Rhythm(input, arr));
    merge(validateStep3Dynamics(arr));
    return total;
}

// --- JSON-сериализация и сетевой HTTPS REST API клиент (WinHTTP / curl) ---
string jsonEscape(const string& s) {
    ostringstream o;
    for (unsigned char c : s) {
        switch (c) {
        case '"':  o << "\\\""; break;
        case '\\': o << "\\\\"; break;
        case '\b': o << "\\b"; break;
        case '\f': o << "\\f"; break;
        case '\n': o << "\\n"; break;
        case '\r': o << "\\r"; break;
        case '\t': o << "\\t"; break;
        default:
            if (c < 0x20)
                o << "\\u" << hex << setw(4) << setfill('0') << static_cast<int>(c) << dec;
            else
                o << static_cast<char>(c);
        }
    }
    return o.str();
}

void appendUtf8(string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    }
    else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

string extractJsonStringAfter(const string& json, const string& anchor, const string& key) {
    size_t pos = 0;
    if (!anchor.empty()) {
        pos = json.find(anchor);
        if (pos == string::npos) pos = 0;
    }
    string pattern = "\"" + key + "\"";
    pos = json.find(pattern, pos);
    if (pos == string::npos) return "";
    pos += pattern.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' ||
        json[pos] == '\n' || json[pos] == '\r' || json[pos] == ':')) pos++;
    if (pos >= json.size() || json[pos] != '"') return "";
    pos++;
    string result;
    while (pos < json.size()) {
        char c = json[pos++];
        if (c == '"') break;
        if (c == '\\' && pos < json.size()) {
            char esc = json[pos++];
            switch (esc) {
            case '"':  result.push_back('"'); break;
            case '\\': result.push_back('\\'); break;
            case '/':  result.push_back('/'); break;
            case 'b':  result.push_back('\b'); break;
            case 'f':  result.push_back('\f'); break;
            case 'n':  result.push_back('\n'); break;
            case 'r':  result.push_back('\r'); break;
            case 't':  result.push_back('\t'); break;
            case 'u':
                if (pos + 4 <= json.size()) {
                    string hexStr = json.substr(pos, 4);
                    pos += 4;
                    try { appendUtf8(result, static_cast<uint32_t>(stoul(hexStr, nullptr, 16))); }
                    catch (...) {}
                }
                break;
            default: result.push_back(esc); break;
            }
        }
        else {
            result.push_back(c);
        }
    }
    return result;
}

// Формирование точного тела JSON-запроса (используется и при отправке, и при логировании)
string buildApiPayload(const ApiConfig& cfg, const string& prompt) {
    ostringstream tempSs, topPSs;
    tempSs << fixed << setprecision(2) << cfg.temperature;
    topPSs << fixed << setprecision(2) << cfg.topP;
    bool useTopP = effectiveSendTopP(cfg);

    if (cfg.provider == "gemini") {
        ostringstream p;
        p << "{\"contents\":[{\"parts\":[{\"text\":\"" << jsonEscape(prompt) << "\"}]}],"
            << "\"generationConfig\":{\"temperature\":" << tempSs.str();
        if (useTopP) p << ",\"topP\":" << topPSs.str();
        p << ",\"maxOutputTokens\":" << cfg.maxTokens << "}}";
        return p.str();
    }
    if (cfg.provider == "claude") {
        // Прямой Anthropic Messages API: поле top_p не передается вместе с temperature
        ostringstream p;
        p << "{\"model\":\"" << jsonEscape(cfg.model) << "\","
            << "\"max_tokens\":" << cfg.maxTokens << ","
            << "\"temperature\":" << tempSs.str() << ","
            << "\"messages\":[{\"role\":\"user\",\"content\":\"" << jsonEscape(prompt) << "\"}]}";
        return p.str();
    }
    // OpenRouter или локальный сервер Ollama (OpenAI-совместимый протокол)
    ostringstream p;
    p << "{\"model\":\"" << jsonEscape(cfg.model) << "\","
        << "\"temperature\":" << tempSs.str() << ",";
    if (useTopP) p << "\"top_p\":" << topPSs.str() << ",";
    p << "\"max_tokens\":" << cfg.maxTokens << ","
        << "\"messages\":[{\"role\":\"user\",\"content\":\"" << jsonEscape(prompt) << "\"}]}";
    return p.str();
}

#ifdef _WIN32
wstring toWide(const string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

ApiResponse httpPostJson(const string& host, int port, bool useHttps, const string& path,
    const vector<pair<string, string>>& headers, const string& body) {
    ApiResponse res;
    auto t0 = chrono::steady_clock::now();
    HINTERNET hSession = WinHttpOpen(L"MusicLLMAssistant/3.1", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { res.errorMessage = "WinHttpOpen failed"; return res; }
    WinHttpSetTimeouts(hSession, 15000, 15000, 30000, 90000);

    HINTERNET hConnect = WinHttpConnect(hSession, toWide(host).c_str(), static_cast<INTERNET_PORT>(port), 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        res.errorMessage = "WinHttpConnect failed for host: " + host;
        return res;
    }
    DWORD flags = useHttps ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", toWide(path).c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        res.errorMessage = "WinHttpOpenRequest failed";
        return res;
    }
    string allHeaders = "Content-Type: application/json\r\n";
    for (const auto& kv : headers) allHeaders += kv.first + ": " + kv.second + "\r\n";
    wstring wHeaders = toWide(allHeaders);

    BOOL sent = WinHttpSendRequest(hRequest, wHeaders.c_str(), static_cast<DWORD>(wHeaders.size()),
        const_cast<char*>(body.data()), static_cast<DWORD>(body.size()),
        static_cast<DWORD>(body.size()), 0);
    if (sent && WinHttpReceiveResponse(hRequest, nullptr)) {
        DWORD statusCode = 0, statusSize = sizeof(statusCode);
        WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);
        res.httpStatus = static_cast<int>(statusCode);
        DWORD avail = 0;
        do {
            avail = 0;
            if (!WinHttpQueryDataAvailable(hRequest, &avail) || avail == 0) break;
            string chunk(avail, '\0');
            DWORD readBytes = 0;
            if (WinHttpReadData(hRequest, &chunk[0], avail, &readBytes) && readBytes > 0) {
                chunk.resize(readBytes);
                res.rawBody += chunk;
            }
        } while (avail > 0);
        res.ok = (res.httpStatus >= 200 && res.httpStatus < 300);
        if (!res.ok) res.errorMessage = "HTTP " + to_string(res.httpStatus) + ": " + res.rawBody.substr(0, 240);
    }
    else {
        res.errorMessage = "Ошибка сетевого запроса WinHTTP (код " + to_string(GetLastError()) + ").";
    }
    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    res.latencyMs = chrono::duration_cast<chrono::milliseconds>(chrono::steady_clock::now() - t0).count();
    return res;
}
#else
ApiResponse httpPostJson(const string& host, int port, bool useHttps, const string& path,
    const vector<pair<string, string>>& headers, const string& body) {
    ApiResponse res;
    auto t0 = chrono::steady_clock::now();
    string tmpBody = "tmp_api_payload.json";
    saveToFile(tmpBody, body);
    string url = string(useHttps ? "https://" : "http://") + host + ":" + to_string(port) + path;
    string cmd = "curl -sS -w \"\\n%{http_code}\" -X POST \"" + url + "\" -H \"Content-Type: application/json\" ";
    for (const auto& kv : headers) cmd += "-H \"" + kv.first + ": " + kv.second + "\" ";
    cmd += "--data-binary @" + tmpBody;
    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) { res.errorMessage = "Не удалось запустить curl."; return res; }
    char buf[4096];
    string output;
    while (fgets(buf, sizeof(buf), pipe)) output += buf;
    pclose(pipe);
    fs::remove(tmpBody);
    size_t lastNl = output.rfind('\n');
    if (lastNl != string::npos) {
        try { res.httpStatus = stoi(trim(output.substr(lastNl + 1))); }
        catch (...) {}
        res.rawBody = output.substr(0, lastNl);
    }
    else {
        res.rawBody = output;
    }
    res.ok = (res.httpStatus >= 200 && res.httpStatus < 300);
    if (!res.ok) res.errorMessage = "HTTP " + to_string(res.httpStatus) + ": " + res.rawBody.substr(0, 240);
    res.latencyMs = chrono::duration_cast<chrono::milliseconds>(chrono::steady_clock::now() - t0).count();
    return res;
}
#endif

ApiResponse callLlmApi(const ApiConfig& cfg, const string& prompt) {
    string host, path;
    vector<pair<string, string>> headers;
    int port = cfg.port;
    bool useHttps = cfg.useHttps;
    string payload = buildApiPayload(cfg, prompt);

    if (cfg.provider == "gemini") {
        host = "generativelanguage.googleapis.com";
        port = 443;
        useHttps = true;
        path = "/v1beta/models/" + cfg.model + ":generateContent?key=" + cfg.apiKey;
    }
    else if (cfg.provider == "claude") {
        host = "api.anthropic.com";
        port = 443;
        useHttps = true;
        path = "/v1/messages";
        headers.push_back({ "x-api-key", cfg.apiKey });
        headers.push_back({ "anthropic-version", "2023-06-01" });
    }
    else {
        host = cfg.customHost.empty() ? "openrouter.ai" : cfg.customHost;
        path = cfg.customPath.empty() ? "/api/v1/chat/completions" : cfg.customPath;
        if (!cfg.apiKey.empty()) headers.push_back({ "Authorization", "Bearer " + cfg.apiKey });
        if (cfg.provider == "openrouter") {
            headers.push_back({ "HTTP-Referer", "https://github.com/maksimsurnev/Music-LLM-Assistant" });
            headers.push_back({ "X-Title", "Music-LLM-Assistant" });
        }
    }

    ApiResponse res;
    for (int retry = 0; retry < 5; ++retry) {
        res = httpPostJson(host, port, useHttps, path, headers, payload);
        bool retryable402 = (res.httpStatus == 402 && res.rawBody.find("in_flight") != string::npos);
        bool retryable = (res.httpStatus == 429 || res.httpStatus == 502 ||
            res.httpStatus == 503 || res.httpStatus == 504 || retryable402);
        if (retryable && retry < 4) {
            int waitSec = (retry + 1) * 5;
            cout << "  [Пауза API HTTP " << res.httpStatus << "] Ожидание " << waitSec << " сек перед повтором...\n";
            this_thread::sleep_for(chrono::seconds(waitSec));
            continue;
        }
        break;
    }
    if (cfg.pauseMs > 0) {
        this_thread::sleep_for(chrono::milliseconds(cfg.pauseMs));
    }
    res.endpointUrl = getEndpointUrl(cfg);
    res.requestPayload = payload;
    if (!res.ok) return res;

    if (cfg.provider == "gemini") res.text = extractJsonStringAfter(res.rawBody, "\"parts\"", "text");
    else if (cfg.provider == "claude") res.text = extractJsonStringAfter(res.rawBody, "\"content\"", "text");
    else res.text = extractJsonStringAfter(res.rawBody, "\"message\"", "content");

    if (trim(res.text).empty()) {
        res.ok = false;
        res.errorMessage = "Не удалось извлечь текст ответа из JSON: " + res.rawBody.substr(0, 200);
    }
    return res;
}

// --- Генераторы промптов и строгий парсер меток ---
string extractField(const string& response, const string& prefix) {
    istringstream iss(response);
    string line;
    while (getline(iss, line)) {
        string cleaned = trim(line);
        if (cleaned.rfind(prefix, 0) == 0) return trim(cleaned.substr(prefix.size()));
    }
    return "";
}

string buildSinglePrompt(const MelodyInput& input) {
    string barDurExample = (input.timeSignature == "4/4") ? "1/1" : input.timeSignature;
    ostringstream oss;
    oss << u8"Ты - профессиональный музыкальный аранжировщик.\n"
        << u8"Создай полную символьную аранжировку за один шаг.\n"
        << u8"Параметры: Тональность=" << input.key << u8", Темп=" << input.bpm
        << u8" BPM, Размер=" << input.timeSignature << u8", Жанр=" << input.genre
        << u8", Тактов=" << input.melodyBars.size() << ".\n"
        << u8"Мелодия: " << joinBars(input.melodyBars) << "\n\n"
        << u8"Правила формата (без Markdown, без лишних пояснений):\n"
        << u8"1. Каждый элемент имеет явную длительность через ':' (1/1, 1/2, 1/4, 1/8, 1/16, 3/4, 3/8).\n"
        << u8"2. Сумма длительностей в каждом такте каждой дорожки строго равна " << input.timeSignature << ".\n"
        << u8"3. Все аккорды и басовые ноты (октавы 1-4) строго в тональности " << input.key << ".\n"
        << u8"4. Ударные: только K, S, H, O, C, T, -, допустим '+' (напр. K+H:1/8).\n"
        << u8"Верни строго 4 строки:\n"
        << "CHORDS: | " << input.key << ":" << barDurExample << " | ...\n"
        << "BASS: | A2:1/4 ... | ...\n"
        << "DRUMS: | K+H:1/8 ... | ...\n"
        << u8"DYNAMICS: VELOCITY=92; ARTICULATION=normal; NOTE=<описание от "
        << MIN_DYNAMICS_NOTE_CHARS << u8" символов>\n";
    return oss.str();
}

string buildStep1Prompt(const MelodyInput& input) {
    string barDurExample = (input.timeSignature == "4/4") ? "1/1" : input.timeSignature;
    ostringstream oss;
    oss << u8"Ты - профессиональный музыкальный аранжировщик.\n"
        << u8"Задача (Шаг 1 из 3 - Гармонизация): подбери аккордовую прогрессию строго под исходную мелодию.\n"
        << u8"Параметры: Тональность=" << input.key << u8", Темп=" << input.bpm
        << u8" BPM, Размер=" << input.timeSignature << u8", Жанр=" << input.genre
        << u8", Тактов=" << input.melodyBars.size() << ".\n"
        << u8"Мелодия: " << joinBars(input.melodyBars) << "\n\n"
        << u8"Требования:\n"
        << u8"1. Ровно " << input.melodyBars.size() << u8" тактов через '|'.\n"
        << u8"2. Каждый аккорд с длительностью (напр. " << input.key << ":" << barDurExample
        << u8"); сумма длительностей в такте строго равна " << input.timeSignature << ".\n"
        << u8"3. Все аккорды принадлежат диатонике тональности " << input.key
        << u8" (в миноре допустима доминанта V/V7).\n"
        << u8"Верни строго одну строку без Markdown:\n"
        << u8"CHORDS: | аккорд:длит | ...\n";
    return oss.str();
}

string buildStep2Prompt(const MelodyInput& input, const Arrangement& arr) {
    ostringstream oss;
    oss << u8"Ты - профессиональный музыкальный аранжировщик.\n"
        << u8"Задача (Шаг 2 из 3 - Ритм-секция): создай партию бас-гитары и ударных строго по утвержденным аккордам.\n"
        << u8"Параметры: Тональность=" << input.key << u8", Темп=" << input.bpm
        << u8" BPM, Размер=" << input.timeSignature << u8", Жанр=" << input.genre
        << u8", Тактов=" << input.melodyBars.size() << ".\n"
        << u8"Мелодия: " << joinBars(input.melodyBars) << "\n"
        << u8"Утвержденные аккорды: " << joinBars(arr.chordsBars) << "\n\n"
        << u8"Требования:\n"
        << u8"1. В обеих дорожках ровно " << input.melodyBars.size() << u8" тактов через '|'.\n"
        << u8"2. Сумма длительностей в такте строго равна " << input.timeSignature << ".\n"
        << u8"3. BASS: ноты с октавой 1-4 в тональности " << input.key << u8", первая нота такта входит в аккорд.\n"
        << u8"4. DRUMS: только K, S, H, O, C, T, - (допустим '+').\n"
        << u8"Верни строго две строки без Markdown:\n"
        << u8"BASS: | нота:длит ... | ...\n"
        << u8"DRUMS: | удар:длит ... | ...\n";
    return oss.str();
}

string buildStep3Prompt(const MelodyInput& input, const Arrangement& arr) {
    ostringstream oss;
    oss << u8"Ты - саунд-продюсер и аранжировщик.\n"
        << u8"Задача (Шаг 3 из 3 - Параметры исполнения и динамика): задай параметры MIDI и инструкцию по динамике.\n"
        << u8"Партитура (" << input.genre << ", " << input.bpm << " BPM, "
        << input.key << ", " << input.timeSignature << "):\n"
        << "MELODY: " << joinBars(input.melodyBars) << "\n"
        << "CHORDS: " << joinBars(arr.chordsBars) << "\n"
        << "BASS: " << joinBars(arr.bassBars) << "\n"
        << "DRUMS: " << joinBars(arr.drumsBars) << "\n\n"
        << u8"Верни строго одну строку без Markdown:\n"
        << u8"DYNAMICS: VELOCITY=<40-127>; ARTICULATION=<legato|staccato|normal|accented>; NOTE=<описание от "
        << MIN_DYNAMICS_NOTE_CHARS << u8" символов>\n";
    return oss.str();
}

string buildCorrectionPrompt(const string& originalPrompt, const string& badResponse, const ValidationReport& err) {
    ostringstream oss;
    oss << originalPrompt << u8"\n\nПредыдущий ответ не прошел автоматическую валидацию:\n"
        << badResponse << u8"\nСписок ошибок:\n";
    for (size_t i = 0; i < err.messages.size(); ++i) oss << (i + 1) << ") " << err.messages[i] << "\n";
    oss << u8"\nИсправь все ошибки и верни только исправленный ответ в точном формате.\n";
    return oss.str();
}

// --- Экспорт в Standard MIDI File (Format 1) и PCM WAV ---
struct MidiEvent {
    uint32_t absTick = 0;
    int priority = 0;
    vector<uint8_t> data;
};

void writeBigEndian16(vector<uint8_t>& buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>(v & 0xFF));
}

void writeBigEndian32(vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>(v & 0xFF));
}

void writeVLQ(vector<uint8_t>& buf, uint32_t value) {
    uint8_t temp[5];
    int count = 0;
    temp[count++] = static_cast<uint8_t>(value & 0x7F);
    while ((value >>= 7) > 0) temp[count++] = static_cast<uint8_t>((value & 0x7F) | 0x80);
    for (int i = count - 1; i >= 0; --i) buf.push_back(temp[i]);
}

void appendTrackChunk(vector<uint8_t>& fileBuf, vector<MidiEvent>& events) {
    sort(events.begin(), events.end(), [](const MidiEvent& a, const MidiEvent& b) {
        if (a.absTick != b.absTick) return a.absTick < b.absTick;
        return a.priority < b.priority;
        });
    vector<uint8_t> trackData;
    uint32_t prevTick = 0;
    for (const auto& ev : events) {
        uint32_t delta = (ev.absTick >= prevTick) ? (ev.absTick - prevTick) : 0;
        prevTick = ev.absTick;
        writeVLQ(trackData, delta);
        trackData.insert(trackData.end(), ev.data.begin(), ev.data.end());
    }
    trackData.insert(trackData.end(), { 0x00, 0xFF, 0x2F, 0x00 });
    fileBuf.insert(fileBuf.end(), { 'M', 'T', 'r', 'k' });
    writeBigEndian32(fileBuf, static_cast<uint32_t>(trackData.size()));
    fileBuf.insert(fileBuf.end(), trackData.begin(), trackData.end());
}

void addMidiNote(vector<MidiEvent>& track, uint8_t ch, uint8_t note,
    uint32_t startTick, uint32_t gateTicks, uint8_t vel) {
    if (gateTicks == 0) gateTicks = 1;
    track.push_back({ startTick, 2,{ static_cast<uint8_t>(0x90 | (ch & 0x0F)), note, vel } });
    track.push_back({ startTick + gateTicks, 1,{ static_cast<uint8_t>(0x80 | (ch & 0x0F)), note, 0 } });
}

double articulationGateFactor(const string& art) {
    if (art == "staccato") return 0.55;
    if (art == "legato") return 0.98;
    if (art == "accented") return 0.90;
    return 0.85;
}

array<uint8_t, 3> chooseGenreInstruments(const string& genreRaw) {
    string g = toLowerAscii(genreRaw);
    if (g.find("punk") != string::npos || g.find("rock") != string::npos) return { 29, 30, 34 };
    if (g.find("lo-fi") != string::npos || g.find("jazz") != string::npos) return { 4, 4, 33 };
    if (g.find("synth") != string::npos) return { 80, 89, 38 };
    if (g.find("acoustic") != string::npos || g.find("folk") != string::npos) return { 25, 24, 32 };
    return { 0, 0, 33 };
}

bool exportToMidi(const string& filename, const MelodyInput& input, const Arrangement& arr) {
    int barTicks = timeSignatureToBarTicks(input.timeSignature);
    if (barTicks <= 0) return false;
    uint8_t baseVel = static_cast<uint8_t>(clamp(arr.velocity > 0 ? arr.velocity : 90, 40, 127));
    double gateFactor = articulationGateFactor(arr.articulation);
    auto instruments = chooseGenreInstruments(input.genre);

    vector<MidiEvent> metaTrack;
    uint8_t tsNum = 4, tsDenPow = 2;
    if (input.timeSignature == "3/4") { tsNum = 3; tsDenPow = 2; }
    else if (input.timeSignature == "6/8") { tsNum = 6; tsDenPow = 3; }
    metaTrack.push_back({ 0, 0,{ 0xFF, 0x58, 0x04, tsNum, tsDenPow, 24, 8 } });
    uint32_t usPerQuarter = static_cast<uint32_t>(60000000 / max(40, input.bpm));
    metaTrack.push_back({ 0, 0,{ 0xFF, 0x51, 0x03,
        static_cast<uint8_t>((usPerQuarter >> 16) & 0xFF),
        static_cast<uint8_t>((usPerQuarter >> 8) & 0xFF),
        static_cast<uint8_t>(usPerQuarter & 0xFF) } });

    vector<MidiEvent> melodyTrack, chordsTrack, bassTrack, drumsTrack;
    melodyTrack.push_back({ 0, 0,{ 0xC0, instruments[0] } });
    chordsTrack.push_back({ 0, 0,{ 0xC1, instruments[1] } });
    bassTrack.push_back({ 0, 0,{ 0xC2, instruments[2] } });

    for (size_t b = 0; b < input.melodyBars.size(); ++b) {
        uint32_t cur = static_cast<uint32_t>(b * barTicks);
        istringstream bs(input.melodyBars[b]);
        string tok;
        while (bs >> tok) {
            TimedToken tt;
            if (!parseTimedToken(tok, tt)) continue;
            int midi = 0, oct = 0, pc = 0;
            if (tt.symbol != "R" && tt.symbol != "-" && parseNoteWithOctave(tt.symbol, midi, oct, pc)) {
                addMidiNote(melodyTrack, 0, static_cast<uint8_t>(midi), cur,
                    static_cast<uint32_t>(tt.durationTicks * gateFactor),
                    static_cast<uint8_t>(min(127, baseVel + 10)));
            }
            cur += static_cast<uint32_t>(tt.durationTicks);
        }
    }
    for (size_t b = 0; b < arr.chordsBars.size(); ++b) {
        uint32_t cur = static_cast<uint32_t>(b * barTicks);
        istringstream bs(arr.chordsBars[b]);
        string tok;
        while (bs >> tok) {
            TimedToken tt;
            if (!parseTimedToken(tok, tt)) continue;
            int rootPc = 0;
            vector<int> pcs;
            bool isRest = false;
            if (parseChordSymbol(tt.symbol, rootPc, pcs, isRest) && !isRest) {
                uint32_t gate = static_cast<uint32_t>(tt.durationTicks * 0.92);
                for (size_t k = 0; k < pcs.size(); ++k) {
                    int m = 48 + pcs[k];
                    if (k > 0 && m < 48 + rootPc) m += 12;
                    addMidiNote(chordsTrack, 1, static_cast<uint8_t>(m), cur, gate,
                        static_cast<uint8_t>(max(40, baseVel - 15)));
                }
            }
            cur += static_cast<uint32_t>(tt.durationTicks);
        }
    }
    for (size_t b = 0; b < arr.bassBars.size(); ++b) {
        uint32_t cur = static_cast<uint32_t>(b * barTicks);
        istringstream bs(arr.bassBars[b]);
        string tok;
        while (bs >> tok) {
            TimedToken tt;
            if (!parseTimedToken(tok, tt)) continue;
            int midi = 0, oct = 0, pc = 0;
            if (tt.symbol != "R" && tt.symbol != "-" && parseNoteWithOctave(tt.symbol, midi, oct, pc)) {
                addMidiNote(bassTrack, 2, static_cast<uint8_t>(midi), cur,
                    static_cast<uint32_t>(tt.durationTicks * gateFactor), baseVel);
            }
            cur += static_cast<uint32_t>(tt.durationTicks);
        }
    }
    for (size_t b = 0; b < arr.drumsBars.size(); ++b) {
        uint32_t cur = static_cast<uint32_t>(b * barTicks);
        istringstream bs(arr.drumsBars[b]);
        string tok;
        while (bs >> tok) {
            TimedToken tt;
            if (!parseTimedToken(tok, tt)) continue;
            vector<int> hits;
            if (parseDrumSymbol(tt.symbol, hits)) {
                for (int d : hits) {
                    addMidiNote(drumsTrack, 9, static_cast<uint8_t>(d), cur,
                        min<uint32_t>(120, static_cast<uint32_t>(tt.durationTicks)), baseVel);
                }
            }
            cur += static_cast<uint32_t>(tt.durationTicks);
        }
    }

    vector<uint8_t> midiFile;
    midiFile.insert(midiFile.end(), { 'M', 'T', 'h', 'd' });
    writeBigEndian32(midiFile, 6);
    writeBigEndian16(midiFile, 1);
    writeBigEndian16(midiFile, 5);
    writeBigEndian16(midiFile, static_cast<uint16_t>(TPQ));
    appendTrackChunk(midiFile, metaTrack);
    appendTrackChunk(midiFile, melodyTrack);
    appendTrackChunk(midiFile, chordsTrack);
    appendTrackChunk(midiFile, bassTrack);
    appendTrackChunk(midiFile, drumsTrack);

    ofstream out(filename, ios::binary);
    if (!out.is_open()) return false;
    out.write(reinterpret_cast<const char*>(midiFile.data()), static_cast<streamsize>(midiFile.size()));
    return out.good();
}

bool exportToWav(const string& filename, const MelodyInput& input, const Arrangement& arr) {
    int barTicks = timeSignatureToBarTicks(input.timeSignature);
    if (barTicks <= 0) return false;
    const int sampleRate = 22050;
    double secPerTick = 60.0 / (max(40, input.bpm) * static_cast<double>(TPQ));
    double totalSec = input.melodyBars.size() * barTicks * secPerTick + 0.6;
    vector<double> mix(static_cast<size_t>(totalSec * sampleRate), 0.0);
    double velScale = clamp((arr.velocity > 0 ? arr.velocity : 90) / 127.0, 0.3, 1.0);
    double gateFactor = articulationGateFactor(arr.articulation);

    auto midiToFreq = [](int midi) { return 440.0 * pow(2.0, (midi - 69) / 12.0); };
    auto renderTone = [&](int midi, double startSec, double durSec, double gain, int waveType) {
        size_t s0 = static_cast<size_t>(startSec * sampleRate);
        size_t len = static_cast<size_t>(durSec * sampleRate);
        double freq = midiToFreq(midi);
        for (size_t i = 0; i < len && s0 + i < mix.size(); ++i) {
            double t = static_cast<double>(i) / sampleRate;
            double env = min(1.0, t / 0.01) * exp(-2.2 * t / max(0.05, durSec));
            double ph = 2.0 * PI * freq * t;
            double sample = (waveType == 0)
                ? (0.65 * sin(ph) + 0.25 * sin(2.0 * ph) + 0.10 * sin(3.0 * ph))
                : (waveType == 1 ? (0.80 * sin(ph) + 0.20 * sin(2.0 * ph))
                    : (0.75 * sin(ph) + 0.25 * sin(2.0 * ph)));
            mix[s0 + i] += sample * env * gain * velScale;
        }
        };
    uint32_t rng = 123456789u;
    auto nextNoise = [&]() -> double {
        rng = rng * 1664525u + 1013904223u;
        return (static_cast<double>(rng & 0xFFFF) / 32768.0) - 1.0;
        };
    auto renderDrum = [&](int drumMidi, double startSec) {
        size_t s0 = static_cast<size_t>(startSec * sampleRate);
        double dur = (drumMidi == 49) ? 0.35 : (drumMidi == 42 ? 0.06 : 0.16);
        size_t len = static_cast<size_t>(dur * sampleRate);
        for (size_t i = 0; i < len && s0 + i < mix.size(); ++i) {
            double t = static_cast<double>(i) / sampleRate;
            double s = 0.0;
            if (drumMidi == 36) s = sin(2.0 * PI * (140.0 * exp(-22.0 * t) + 45.0) * t) * exp(-12.0 * t) * 0.55;
            else if (drumMidi == 38) s = (0.4 * sin(2.0 * PI * 190.0 * t) + 0.6 * nextNoise()) * exp(-18.0 * t) * 0.38;
            else if (drumMidi == 45) s = sin(2.0 * PI * (130.0 * exp(-10.0 * t) + 85.0) * t) * exp(-10.0 * t) * 0.38;
            else s = nextNoise() * exp(-(drumMidi == 49 ? 6.0 : (drumMidi == 46 ? 12.0 : 45.0)) * t) * 0.20;
            mix[s0 + i] += s * velScale;
        }
        };

    for (size_t b = 0; b < input.melodyBars.size(); ++b) {
        int cur = static_cast<int>(b) * barTicks;
        istringstream bs(input.melodyBars[b]);
        string tok;
        while (bs >> tok) {
            TimedToken tt;
            if (!parseTimedToken(tok, tt)) continue;
            int m = 0, o = 0, p = 0;
            if (tt.symbol != "R" && tt.symbol != "-" && parseNoteWithOctave(tt.symbol, m, o, p))
                renderTone(m, cur * secPerTick, tt.durationTicks * secPerTick * gateFactor, 0.35, 0);
            cur += tt.durationTicks;
        }
    }
    for (size_t b = 0; b < arr.chordsBars.size(); ++b) {
        int cur = static_cast<int>(b) * barTicks;
        istringstream bs(arr.chordsBars[b]);
        string tok;
        while (bs >> tok) {
            TimedToken tt;
            if (!parseTimedToken(tok, tt)) continue;
            int r = 0; vector<int> pcs; bool rest = false;
            if (parseChordSymbol(tt.symbol, r, pcs, rest) && !rest) {
                for (size_t k = 0; k < pcs.size(); ++k) {
                    int m = 48 + pcs[k];
                    if (k > 0 && m < 48 + r) m += 12;
                    renderTone(m, cur * secPerTick, tt.durationTicks * secPerTick * 0.92, 0.12, 1);
                }
            }
            cur += tt.durationTicks;
        }
    }
    for (size_t b = 0; b < arr.bassBars.size(); ++b) {
        int cur = static_cast<int>(b) * barTicks;
        istringstream bs(arr.bassBars[b]);
        string tok;
        while (bs >> tok) {
            TimedToken tt;
            if (!parseTimedToken(tok, tt)) continue;
            int m = 0, o = 0, p = 0;
            if (tt.symbol != "R" && tt.symbol != "-" && parseNoteWithOctave(tt.symbol, m, o, p))
                renderTone(m, cur * secPerTick, tt.durationTicks * secPerTick * gateFactor, 0.32, 2);
            cur += tt.durationTicks;
        }
    }
    for (size_t b = 0; b < arr.drumsBars.size(); ++b) {
        int cur = static_cast<int>(b) * barTicks;
        istringstream bs(arr.drumsBars[b]);
        string tok;
        while (bs >> tok) {
            TimedToken tt;
            if (!parseTimedToken(tok, tt)) continue;
            vector<int> hits;
            if (parseDrumSymbol(tt.symbol, hits))
                for (int d : hits) renderDrum(d, cur * secPerTick);
            cur += tt.durationTicks;
        }
    }

    double peak = 0.001;
    for (double v : mix) peak = max(peak, fabs(v));
    double norm = 0.85 / peak;
    uint32_t dataBytes = static_cast<uint32_t>(mix.size() * 2);
    uint32_t riffSize = 36 + dataBytes, fmtSize = 16, byteRate = sampleRate * 2;
    uint16_t audioFmt = 1, channels = 1, blockAlign = 2, bitsPerSample = 16;

    ofstream out(filename, ios::binary);
    if (!out.is_open()) return false;
    out.write("RIFF", 4);
    out.write(reinterpret_cast<const char*>(&riffSize), 4);
    out.write("WAVEfmt ", 8);
    out.write(reinterpret_cast<const char*>(&fmtSize), 4);
    out.write(reinterpret_cast<const char*>(&audioFmt), 2);
    out.write(reinterpret_cast<const char*>(&channels), 2);
    out.write(reinterpret_cast<const char*>(&sampleRate), 4);
    out.write(reinterpret_cast<const char*>(&byteRate), 4);
    out.write(reinterpret_cast<const char*>(&blockAlign), 2);
    out.write(reinterpret_cast<const char*>(&bitsPerSample), 2);
    out.write("data", 4);
    out.write(reinterpret_cast<const char*>(&dataBytes), 4);
    for (double v : mix) {
        int16_t s = static_cast<int16_t>(clamp(v * norm * 32767.0, -32768.0, 32767.0));
        out.write(reinterpret_cast<const char*>(&s), 2);
    }
    return out.good();
}

// --- Оркестратор конвейера (Single, Chain без повторов и Chain с автоисправлением) ---
PipelineRunResult runSinglePromptPipeline(const ApiConfig& cfg, const MelodyInput& input) {
    PipelineRunResult res;
    ostringstream log;
    string prompt = buildSinglePrompt(input);
    log << "=== MODE: SINGLE_PROMPT | PROVIDER: " << cfg.provider
        << " | ENDPOINT: " << getEndpointUrl(cfg)
        << " | MODEL: " << cfg.model
        << " | TEMP: " << fixed << setprecision(2) << cfg.temperature
        << " | TOP_P_SENT: " << formatLoggedTopP(cfg)
        << " | MAX_TOKENS: " << cfg.maxTokens << " ===\n";
    log << "--- PROMPT ---\n" << prompt << "\n";

    ApiResponse api = callLlmApi(cfg, prompt);
    res.totalAttempts = 1;
    res.totalLatencyMs = api.latencyMs;
    res.sampleRequestJson = api.requestPayload;
    log << "--- REQUEST_JSON ---\n" << api.requestPayload << "\n";

    if (!api.ok) {
        log << "--- API ERROR ---\n" << api.errorMessage << "\n";
        res.report.hasValidSyntax = false;
        res.report.errSyntaxOther = 1;
        res.report.errorCount = 1;
        res.report.messages.push_back("Ошибка API: " + api.errorMessage);
        res.protocolLog = log.str();
        return res;
    }

    log << "--- RESPONSE (" << api.latencyMs << " ms) ---\n" << api.text << "\n";
    res.arrangement.chordsBars = splitBars(extractField(api.text, "CHORDS:"));
    res.arrangement.bassBars = splitBars(extractField(api.text, "BASS:"));
    res.arrangement.drumsBars = splitBars(extractField(api.text, "DRUMS:"));
    parseDynamicsField(extractField(api.text, "DYNAMICS:"), res.arrangement);
    res.report = validateArrangement(input, res.arrangement);
    res.success = res.report.isOk();
    log << "--- VALIDATION: errors=" << res.report.errorCount << " ---\n";
    for (const string& m : res.report.messages) log << "  * " << m << "\n";
    res.protocolLog = log.str();
    return res;
}

PipelineRunResult runChainedPipeline(const ApiConfig& cfg, const MelodyInput& input,
    int maxAttemptsPerStep = MAX_CORRECTION_RETRIES,
    bool verbose = true) {
    maxAttemptsPerStep = clamp(maxAttemptsPerStep, 1, MAX_CORRECTION_RETRIES);
    PipelineRunResult res;
    ostringstream log;
    string modeLabel = (maxAttemptsPerStep == 1) ? "PROMPT_CHAINING_NO_RETRY" : "PROMPT_CHAINING_WITH_FIX";
    log << "=== MODE: " << modeLabel
        << " | PROVIDER: " << cfg.provider
        << " | ENDPOINT: " << getEndpointUrl(cfg)
        << " | MODEL: " << cfg.model
        << " | TEMP: " << fixed << setprecision(2) << cfg.temperature
        << " | TOP_P_SENT: " << formatLoggedTopP(cfg)
        << " | MAX_TOKENS: " << cfg.maxTokens
        << " | MAX_ATTEMPTS_PER_STEP: " << maxAttemptsPerStep << " ===\n";

    ValidationReport melCheck = validateMelody(input);
    if (!melCheck.isOk()) {
        res.report = melCheck;
        log << "[ABORT] Исходная мелодия невалидна.\n";
        res.protocolLog = log.str();
        return res;
    }

    // Шаг 1: Гармонизация
    string baseP1 = buildStep1Prompt(input), curP1 = baseP1;
    bool step1Ok = false;
    ValidationReport lastV1;
    for (int attempt = 1; attempt <= maxAttemptsPerStep; ++attempt) {
        res.totalAttempts++;
        res.step1Attempts++;
        if (verbose)
            cout << "[Шаг 1/3 - Гармонизация] Запрос к " << cfg.model
            << " (попытка " << attempt << "/" << maxAttemptsPerStep << ")...\n";
        log << "\n--- STEP 1 ATTEMPT " << attempt << " PROMPT ---\n" << curP1 << "\n";
        ApiResponse api = callLlmApi(cfg, curP1);
        res.totalLatencyMs += api.latencyMs;
        if (res.sampleRequestJson.empty()) res.sampleRequestJson = api.requestPayload;
        if (!api.ok) {
            log << "[API ERROR] " << api.errorMessage << "\n";
            if (verbose) cout << "[ОШИБКА API] " << api.errorMessage << "\n";
            addErr(lastV1, lastV1.hasValidSyntax, ErrorCategory::SyntaxOther, "Ошибка API на шаге 1: " + api.errorMessage);
            break;
        }
        log << "--- STEP 1 ATTEMPT " << attempt << " RESPONSE (" << api.latencyMs << " ms) ---\n" << api.text << "\n";
        res.arrangement.chordsBars = splitBars(extractField(api.text, "CHORDS:"));
        lastV1 = validateStep1Chords(input, res.arrangement);
        if (lastV1.isOk()) {
            step1Ok = true;
            if (verbose) cout << "[OK] Шаг 1 пройден. Получены аккорды: " << joinBars(res.arrangement.chordsBars) << "\n";
            break;
        }
        log << "--- STEP 1 VALIDATION FAILED (" << lastV1.errorCount << " errors) ---\n";
        for (const string& m : lastV1.messages) log << "  * " << m << "\n";
        if (verbose) cout << "[ПОВТОР] Шаг 1 отклонен (" << lastV1.errorCount << " ошибок).\n";
        if (attempt < maxAttemptsPerStep) curP1 = buildCorrectionPrompt(baseP1, api.text, lastV1);
    }
    if (!step1Ok) {
        res.report = lastV1;
        res.retriedSteps = (res.step1Attempts > 1 ? 1 : 0);
        log << "[ABORT] Шаг 1 не пройден (ошибок: " << res.report.errorCount << "). Переход к Шагу 2 заблокирован.\n";
        if (verbose) cout << "[ОТКЛОНЕНО] Шаг 1 не пройден. Переход к Шагу 2 заблокирован.\n";
        res.protocolLog = log.str();
        return res;
    }

    // Шаг 2: Ритм-секция
    string baseP2 = buildStep2Prompt(input, res.arrangement), curP2 = baseP2;
    bool step2Ok = false;
    ValidationReport lastV2;
    for (int attempt = 1; attempt <= maxAttemptsPerStep; ++attempt) {
        res.totalAttempts++;
        res.step2Attempts++;
        if (verbose)
            cout << "[Шаг 2/3 - Ритм-секция] Запрос к " << cfg.model
            << " (попытка " << attempt << "/" << maxAttemptsPerStep << ")...\n";
        log << "\n--- STEP 2 ATTEMPT " << attempt << " PROMPT ---\n" << curP2 << "\n";
        ApiResponse api = callLlmApi(cfg, curP2);
        res.totalLatencyMs += api.latencyMs;
        if (!api.ok) {
            log << "[API ERROR] " << api.errorMessage << "\n";
            if (verbose) cout << "[ОШИБКА API] " << api.errorMessage << "\n";
            addErr(lastV2, lastV2.hasValidSyntax, ErrorCategory::SyntaxOther, "Ошибка API на шаге 2: " + api.errorMessage);
            break;
        }
        log << "--- STEP 2 ATTEMPT " << attempt << " RESPONSE (" << api.latencyMs << " ms) ---\n" << api.text << "\n";
        res.arrangement.bassBars = splitBars(extractField(api.text, "BASS:"));
        res.arrangement.drumsBars = splitBars(extractField(api.text, "DRUMS:"));
        lastV2 = validateStep2Rhythm(input, res.arrangement);
        if (lastV2.isOk()) {
            step2Ok = true;
            if (verbose) cout << "[OK] Шаг 2 пройден. Получены бас и ударные.\n";
            break;
        }
        log << "--- STEP 2 VALIDATION FAILED (" << lastV2.errorCount << " errors) ---\n";
        for (const string& m : lastV2.messages) log << "  * " << m << "\n";
        if (verbose) cout << "[ПОВТОР] Шаг 2 отклонен (" << lastV2.errorCount << " ошибок).\n";
        if (attempt < maxAttemptsPerStep) curP2 = buildCorrectionPrompt(baseP2, api.text, lastV2);
    }
    if (!step2Ok) {
        res.report = lastV2;
        res.retriedSteps = (res.step1Attempts > 1 ? 1 : 0) + (res.step2Attempts > 1 ? 1 : 0);
        log << "[ABORT] Шаг 2 не пройден (ошибок: " << res.report.errorCount << "). Переход к Шагу 3 заблокирован.\n";
        if (verbose) cout << "[ОТКЛОНЕНО] Шаг 2 не пройден. Переход к Шагу 3 заблокирован.\n";
        res.protocolLog = log.str();
        return res;
    }

    // Шаг 3: Динамика и параметры исполнения
    string baseP3 = buildStep3Prompt(input, res.arrangement), curP3 = baseP3;
    bool step3Ok = false;
    ValidationReport lastV3;
    for (int attempt = 1; attempt <= maxAttemptsPerStep; ++attempt) {
        res.totalAttempts++;
        res.step3Attempts++;
        if (verbose)
            cout << "[Шаг 3/3 - Динамика] Запрос к " << cfg.model
            << " (попытка " << attempt << "/" << maxAttemptsPerStep << ")...\n";
        log << "\n--- STEP 3 ATTEMPT " << attempt << " PROMPT ---\n" << curP3 << "\n";
        ApiResponse api = callLlmApi(cfg, curP3);
        res.totalLatencyMs += api.latencyMs;
        if (!api.ok) {
            log << "[API ERROR] " << api.errorMessage << "\n";
            if (verbose) cout << "[ОШИБКА API] " << api.errorMessage << "\n";
            addErr(lastV3, lastV3.hasValidSyntax, ErrorCategory::SyntaxOther, "Ошибка API на шаге 3: " + api.errorMessage);
            break;
        }
        log << "--- STEP 3 ATTEMPT " << attempt << " RESPONSE (" << api.latencyMs << " ms) ---\n" << api.text << "\n";
        parseDynamicsField(extractField(api.text, "DYNAMICS:"), res.arrangement);
        lastV3 = validateStep3Dynamics(res.arrangement);
        if (lastV3.isOk()) {
            step3Ok = true;
            if (verbose) cout << "[OK] Шаг 3 пройден. Получены параметры динамики.\n";
            break;
        }
        log << "--- STEP 3 VALIDATION FAILED (" << lastV3.errorCount << " errors) ---\n";
        for (const string& m : lastV3.messages) log << "  * " << m << "\n";
        if (verbose) cout << "[ПОВТОР] Шаг 3 отклонен (" << lastV3.errorCount << " ошибок).\n";
        if (attempt < maxAttemptsPerStep) curP3 = buildCorrectionPrompt(baseP3, api.text, lastV3);
    }

    res.report = step3Ok ? validateArrangement(input, res.arrangement) : lastV3;
    res.success = step1Ok && step2Ok && step3Ok && res.report.isOk();
    res.retriedSteps = (res.step1Attempts > 1 ? 1 : 0) +
        (res.step2Attempts > 1 ? 1 : 0) +
        (res.step3Attempts > 1 ? 1 : 0);
    res.passedAfterRetry = res.success && (res.totalAttempts > 3);
    log << "\n=== FINAL VALIDATION: success=" << (res.success ? "true" : "false")
        << ", errors=" << res.report.errorCount
        << ", total_attempts=" << res.totalAttempts
        << ", passed_after_retry=" << (res.passedAfterRetry ? "true" : "false") << " ===\n";
    for (const string& m : res.report.messages) log << "  * " << m << "\n";
    res.protocolLog = log.str();
    return res;
}

// --- Форматирование вывода, датасет из 15 мелодий и автотест ---
string buildArrangementTableText(const MelodyInput& input, const Arrangement& arr) {
    size_t maxBars = max({ input.melodyBars.size(), arr.chordsBars.size(),
                          arr.bassBars.size(), arr.drumsBars.size() });
    vector<size_t> colWidth(maxBars, 6);
    auto updateWidths = [&](const vector<string>& track) {
        for (size_t i = 0; i < track.size(); ++i) colWidth[i] = max(colWidth[i], track[i].size());
        };
    updateWidths(input.melodyBars);
    updateWidths(arr.chordsBars);
    updateWidths(arr.bassBars);
    updateWidths(arr.drumsBars);

    auto formatRow = [&](const string& label, const vector<string>& track) {
        ostringstream row;
        row << left << setw(10) << label << "|";
        for (size_t i = 0; i < maxBars; ++i) {
            string cell = (i < track.size()) ? track[i] : "---";
            row << " " << left << setw(static_cast<int>(colWidth[i])) << cell << " |";
        }
        return row.str();
        };
    ostringstream oss;
    oss << "======================================================================\n";
    oss << "АРАНЖИРОВКА: " << input.title << " (" << input.genre << ", " << input.bpm
        << " BPM, " << input.timeSignature << ", Тональность: " << input.key
        << ", " << input.melodyBars.size() << " такта)\n";
    oss << "======================================================================\n";
    oss << formatRow("MELODY", input.melodyBars) << "\n";
    oss << formatRow("CHORDS", arr.chordsBars) << "\n";
    oss << formatRow("BASS", arr.bassBars) << "\n";
    oss << formatRow("DRUMS", arr.drumsBars) << "\n";
    oss << "----------------------------------------------------------------------\n";
    oss << "VELOCITY: " << arr.velocity << " | ARTICULATION: " << arr.articulation << "\n";
    oss << "DYNAMICS: " << arr.dynamicsNote << "\n";
    return oss.str();
}

void printValidationReport(const ValidationReport& r) {
    cout << "\n=== ПОДРОБНЫЙ ОТЧЕТ ВАЛИДАЦИИ ===\n";
    cout << "Исходная мелодия:      " << (r.melodyValid ? "OK" : "ОШИБКА") << "\n";
    cout << "Синтаксис меток:       " << (r.hasValidSyntax ? "OK" : "ОШИБКА") << "\n";
    cout << "Синхронизация тактов:  " << (r.isBarCountSynced ? "OK" : "ОШИБКА") << "\n";
    cout << "Корректность аккордов: " << (r.areChordsValid ? "OK" : "ОШИБКА") << "\n";
    cout << "Соответствие ладу:     " << (r.isKeyCompliant ? "OK" : "ОШИБКА") << "\n";
    cout << "Партия баса:           " << (r.isBassValid ? "OK" : "ОШИБКА") << "\n";
    cout << "Партия ударных:        " << (r.isDrumsValid ? "OK" : "ОШИБКА") << "\n";
    cout << "Параметры динамики:    " << (r.isDynamicsValid ? "OK" : "ОШИБКА") << "\n";
    cout << "Всего замечаний:       " << r.errorCount << "\n";
    for (const string& m : r.messages) cout << "  - " << m << "\n";
}

vector<MelodyInput> getBenchmarkDataset15() {
    auto mk = [](string title, string genre, string key, int bpm, string ts, string mel) {
        MelodyInput m;
        m.title = title; m.genre = genre; m.key = key;
        m.bpm = bpm; m.timeSignature = ts; m.melodyBars = splitBars(mel);
        return m;
        };
    return {
        mk("Night Drive", "pop-punk", "Am", 150, "4/4",
           "| E4:1/4 G4:1/4 A4:1/4 B4:1/4 | C5:1/4 B4:1/4 A4:1/4 G4:1/4 | F4:1/4 A4:1/4 C5:1/4 B4:1/4 | E4:1/4 G4:1/4 B4:1/4 E4:1/4 |"),
        mk("Rainy Window", "lo-fi", "C", 82, "4/4",
           "| E4:1/2 G4:1/4 A4:1/4 | G4:1/2 E4:1/4 D4:1/4 | C4:1/2 D4:1/4 E4:1/4 | D4:1/2 R:1/2 |"),
        mk("Evening Waltz", "acoustic", "Dm", 105, "3/4",
           "| D4:1/4 F4:1/4 A4:1/4 | G4:1/4 F4:1/4 E4:1/4 | F4:1/2 D4:1/4 | E4:1/4 G4:1/4 Bb4:1/4 | A4:1/4 G4:1/4 F4:1/4 | D4:1/2 R:1/4 |"),
        mk("Neon Street", "indie-rock", "G", 128, "4/4",
           "| G4:1/4 B4:1/4 D5:1/4 B4:1/4 | A4:1/4 C5:1/4 B4:1/4 A4:1/4 | G4:1/4 E4:1/4 G4:1/4 A4:1/4 | B4:1/2 A4:1/2 | G4:1/4 B4:1/4 D5:1/4 E5:1/4 | D5:1/4 C5:1/4 B4:1/4 A4:1/4 | G4:1/4 F#4:1/4 G4:1/4 A4:1/4 | G4:1/2 R:1/2 |"),
        mk("Distant Echo", "alternative rock", "Em", 116, "6/8",
           "| E4:3/8 G4:3/8 | A4:1/8 B4:1/8 A4:1/8 G4:3/8 | F#4:3/8 G4:3/8 | E4:3/8 B4:3/8 | C5:3/8 B4:3/8 | A4:1/8 G4:1/8 F#4:1/8 G4:3/8 | A4:3/8 F#4:3/8 | E4:3/8 R:3/8 |"),
        mk("Morning Coffee", "jazz-pop", "F", 96, "4/4",
           "| F4:1/4 A4:1/4 C5:1/4 Bb4:1/4 | A4:1/4 G4:1/4 F4:1/2 | G4:1/4 Bb4:1/4 D5:1/4 C5:1/4 | A4:1/2 F4:1/2 |"),
        mk("Midnight Synth", "synthwave", "Bm", 118, "4/4",
           "| B4:1/8 B4:1/8 D5:1/4 F#4:1/4 A4:1/4 | G4:1/4 F#4:1/4 E4:1/2 | D4:1/4 F#4:1/4 A4:1/4 G4:1/4 | F#4:1/2 B4:1/2 |"),
        mk("Autumn Folk", "folk", "D", 110, "3/4",
           "| D4:1/4 F#4:1/4 A4:1/4 | B4:1/4 A4:1/4 G4:1/4 | F#4:1/2 E4:1/4 | D4:1/4 E4:1/4 F#4:1/4 | G4:1/4 F#4:1/4 E4:1/4 | D4:1/2 R:1/4 |"),
        mk("Highway Blues", "blues-rock", "E", 124, "4/4",
           "| E4:1/4 G#4:1/4 B4:1/4 A4:1/4 | G#4:1/4 F#4:1/4 E4:1/2 | A4:1/4 C#5:1/4 B4:1/4 A4:1/4 | G#4:1/2 E4:1/2 | B4:1/4 A4:1/4 G#4:1/4 F#4:1/4 | E4:1/2 R:1/2 |"),
        mk("Glass Ballad", "ballad", "Gm", 74, "4/4",
           "| G4:1/2 Bb4:1/4 D5:1/4 | C5:1/2 Bb4:1/2 | A4:1/4 C5:1/4 Eb5:1/4 D5:1/4 | Bb4:1/2 A4:1/2 | G4:1/4 A4:1/4 Bb4:1/4 C5:1/4 | G4:1/2 R:1/2 |"),
        mk("Skatepark Rush", "pop-punk", "C", 168, "4/4",
           "| C5:1/8 C5:1/8 G4:1/4 A4:1/4 G4:1/4 | F4:1/4 G4:1/4 E4:1/2 | D4:1/4 F4:1/4 A4:1/4 G4:1/4 | G4:1/2 R:1/2 | C5:1/8 C5:1/8 B4:1/4 A4:1/4 G4:1/4 | F4:1/4 E4:1/4 D4:1/2 | E4:1/4 G4:1/4 B4:1/4 A4:1/4 | C5:1/2 R:1/2 |"),
        mk("Velvet Sky", "lo-fi", "Am", 78, "6/8",
           "| A4:3/8 C5:1/8 B4:1/8 A4:1/8 | G4:3/8 E4:3/8 | F4:3/8 A4:1/8 G4:1/8 F4:1/8 | E4:3/8 R:3/8 |"),
        mk("Northern Wind", "indie-rock", "Dm", 132, "4/4",
           "| D4:1/4 F4:1/4 A4:1/4 G4:1/4 | F4:1/4 E4:1/4 D4:1/2 | Bb4:1/4 A4:1/4 G4:1/4 F4:1/4 | E4:1/2 A4:1/2 | D4:1/4 F4:1/4 A4:1/4 C5:1/4 | Bb4:1/4 A4:1/4 G4:1/4 F4:1/4 | G4:1/4 F4:1/4 E4:1/4 C4:1/4 | D4:1/2 R:1/2 |"),
        mk("Harbor Light", "acoustic", "G", 92, "6/8",
           "| G4:3/8 B4:1/8 A4:1/8 G4:1/8 | E4:3/8 G4:3/8 | C5:3/8 B4:1/8 A4:1/8 G4:1/8 | A4:3/8 F#4:3/8 | G4:3/8 D4:3/8 | G4:3/8 R:3/8 |"),
        mk("Silver Horizon", "alternative rock", "F", 122, "3/4",
           "| F4:1/4 A4:1/4 C5:1/4 | D5:1/4 C5:1/4 Bb4:1/4 | A4:1/2 G4:1/4 | F4:1/2 R:1/4 | Bb4:1/4 A4:1/4 G4:1/4 | A4:1/4 G4:1/4 F4:1/4 | G4:1/4 A4:1/4 C5:1/4 | F4:1/2 R:1/4 |")
    };
}

int runValidatorSelfTest() {
    cout << "\n================ АВТОТЕСТ ВАЛИДАТОРА И MIDI/WAV (v3.1) ================\n";
    int failedTests = 0;

    auto ds = getBenchmarkDataset15();
    int dsOk = 0;
    for (const auto& m : ds) if (validateMelody(m).isOk()) dsOk++;
    cout << "[ТЕСТ 1] Проверка датасета из 15 мелодий: " << dsOk << "/15 валидны."
        << (dsOk == 15 ? " [ПРОЙДЕН]" : " [СБОЙ]") << "\n";
    if (dsOk != 15) failedTests++;

    MelodyInput sample = ds[0];
    Arrangement good;
    good.chordsBars = splitBars("| Am:1/1 | C:1/1 | F:1/1 | E5:1/1 |");
    good.bassBars = splitBars("| A2:1/4 A2:1/4 E2:1/4 A2:1/4 | C3:1/4 C3:1/4 G2:1/4 C3:1/4 | F2:1/4 F2:1/4 C2:1/4 F2:1/4 | E2:1/4 E2:1/4 B2:1/4 E2:1/4 |");
    good.drumsBars = splitBars("| K+H:1/8 H:1/8 S+H:1/8 H:1/8 K+H:1/8 K+H:1/8 S+H:1/8 H:1/8 | K+H:1/8 H:1/8 S+H:1/8 H:1/8 K+H:1/8 K+H:1/8 S+H:1/8 H:1/8 | K+H:1/8 H:1/8 S+H:1/8 H:1/8 K+H:1/8 K+H:1/8 S+H:1/8 H:1/8 | K+H:1/8 H:1/8 S+H:1/8 H:1/8 S:1/8 S:1/8 C+K:1/8 C+K:1/8 |");
    parseDynamicsField(u8"VELOCITY=98; ARTICULATION=accented; NOTE=Плотный перегруженный ритм, сбивка и акцент крэша в 4-м такте.", good);
    ValidationReport rGood = validateArrangement(sample, good);
    cout << "[ТЕСТ 2] Корректная аранжировка: ошибок = " << rGood.errorCount
        << (rGood.isOk() ? " [ПРОЙДЕН]" : " [СБОЙ]") << "\n";
    if (!rGood.isOk()) failedTests++;
    if (rGood.isOk()) {
        cout << "  Экспорт MIDI (demo_night_drive.mid): " << (exportToMidi("demo_night_drive.mid", sample, good) ? "OK" : "ОШИБКА") << "\n";
        cout << "  Экспорт WAV  (demo_night_drive.wav): " << (exportToWav("demo_night_drive.wav", sample, good) ? "OK" : "ОШИБКА") << "\n";
    }

    Arrangement bad;
    bad.chordsBars = splitBars("| Am:1/1 | F#m:1/1 | F:1/2 | E5:1/1 |");
    bad.bassBars = splitBars("| F#2:1/4 A2:1/4 E2:1/4 A2:1/4 | HELLO:1/1 | C6:1/1 | E2:1/2 |");
    bad.drumsBars = splitBars("| X+Y:1/4 Z:1/4 | K:1/1 | K:1/1 | K:1/1 |");
    parseDynamicsField("VELOCITY=999; ARTICULATION=fast; NOTE=ok", bad);
    ValidationReport rBad = validateArrangement(sample, bad);
    cout << "[ТЕСТ 3] Заведомо некорректные данные: обнаружено ошибок = " << rBad.errorCount
        << (!rBad.isOk() ? " [ПРОЙДЕН - ЭКСПОРТ ЗАБЛОКИРОВАН]" : " [СБОЙ]") << "\n";
    if (rBad.isOk()) failedTests++;
    printValidationReport(rBad);

    Arrangement utfShort = good;
    parseDynamicsField(u8"VELOCITY=88; ARTICULATION=legato; NOTE=плавность", utfShort);
    ValidationReport rUtfShort = validateStep3Dynamics(utfShort);
    bool t4 = (!rUtfShort.isOk() && countUtf8Chars(utfShort.dynamicsNote) == 9 && utfShort.dynamicsNote.size() == 18);
    cout << "\n[ТЕСТ 4] Кириллица UTF-8 'плавность' (" << countUtf8Chars(utfShort.dynamicsNote)
        << " симв., " << utfShort.dynamicsNote.size() << " байт < порога " << MIN_DYNAMICS_NOTE_CHARS
        << "): отклонено = " << (!rUtfShort.isOk() ? "да" : "нет")
        << (t4 ? " [ПРОЙДЕН]" : " [СБОЙ]") << "\n";
    if (!t4) failedTests++;

    Arrangement utfBelow = good;
    parseDynamicsField(u8"VELOCITY=88; ARTICULATION=legato; NOTE=Мягкий плавный звук", utfBelow);
    ValidationReport rUtfBelow = validateStep3Dynamics(utfBelow);
    bool t5 = (!rUtfBelow.isOk() && countUtf8Chars(utfBelow.dynamicsNote) == MIN_DYNAMICS_NOTE_CHARS - 1);
    cout << "[ТЕСТ 5] Кириллица UTF-8 ниже порога 'Мягкий плавный звук' ("
        << countUtf8Chars(utfBelow.dynamicsNote) << " симв., " << utfBelow.dynamicsNote.size()
        << " байт): отклонено = " << (!rUtfBelow.isOk() ? "да" : "нет")
        << (t5 ? " [ПРОЙДЕН]" : " [СБОЙ]") << "\n";
    if (!t5) failedTests++;

    Arrangement utfBoundary = good;
    parseDynamicsField(u8"VELOCITY=88; ARTICULATION=legato; NOTE=Мягкий плавный ритм.", utfBoundary);
    ValidationReport rUtfBoundary = validateStep3Dynamics(utfBoundary);
    bool t6 = (rUtfBoundary.isOk() && countUtf8Chars(utfBoundary.dynamicsNote) == MIN_DYNAMICS_NOTE_CHARS);
    cout << "[ТЕСТ 6] Кириллица UTF-8 на границе порога 'Мягкий плавный ритм.' ("
        << countUtf8Chars(utfBoundary.dynamicsNote) << " симв., " << utfBoundary.dynamicsNote.size()
        << " байт): принято = " << (rUtfBoundary.isOk() ? "да" : "нет")
        << (t6 ? " [ПРОЙДЕН]" : " [СБОЙ]") << "\n";
    if (!t6) failedTests++;

    string sp = buildSinglePrompt(sample);
    string p3 = buildStep3Prompt(sample, good);
    bool sameThresholdInPrompts = (sp.find(u8"от 20 символов") != string::npos) &&
        (p3.find(u8"от 20 символов") != string::npos);
    ApiConfig cfgClaude;
    cfgClaude.provider = "claude";
    cfgClaude.model = "claude-sonnet-4-5-20250929";
    string claudePayload = buildApiPayload(cfgClaude, "test");
    bool claudeLogHonest = (formatLoggedTopP(cfgClaude) == "not_sent") &&
        (claudePayload.find("top_p") == string::npos);
    ApiConfig cfgGemini;
    cfgGemini.provider = "gemini";
    cfgGemini.model = "gemini-2.5-flash";
    string geminiPayload = buildApiPayload(cfgGemini, "test");
    bool geminiLogHonest = (formatLoggedTopP(cfgGemini) == "0.90") &&
        (geminiPayload.find("\"topP\":0.90") != string::npos);
    bool t7 = sameThresholdInPrompts && claudeLogHonest && geminiLogHonest;
    cout << "[ТЕСТ 7] Единый порог в промптах и честное логирование API (Claude top_p="
        << formatLoggedTopP(cfgClaude) << ", Gemini topP=" << formatLoggedTopP(cfgGemini) << ")"
        << (t7 ? " [ПРОЙДЕН]" : " [СБОЙ]") << "\n";
    if (!t7) failedTests++;

    cout << "=======================================================================\n";
    cout << "Итого провалено тестов: " << failedTests << "\n";
    return failedTests;
}

ApiConfig readApiConfig() {
    ApiConfig cfg;
    cout << "\n=== Настройка LLM API ===\n";
    cout << "Выберите провайдера:\n"
        << "  1) OpenRouter API (openrouter.ai - единый ключ для разных моделей)\n"
        << "  2) Google Gemini API (generativelanguage.googleapis.com)\n"
        << "  3) Anthropic Claude API (api.anthropic.com)\n"
        << "  4) Локальный сервер Ollama (localhost:11434)\n> ";
    string ch;
    getline(cin, ch);
    ch = trim(ch);
    const char* envKey = nullptr;
    if (ch == "2") {
        cfg.provider = "gemini";
        cfg.model = "gemini-2.5-flash";
        cfg.sendTopP = true;
        cfg.pauseMs = 1500;
        envKey = getenv("GEMINI_API_KEY");
    }
    else if (ch == "3") {
        cfg.provider = "claude";
        cfg.model = "claude-sonnet-4-5-20250929";
        cfg.sendTopP = false;
        cfg.pauseMs = 1000;
        envKey = getenv("ANTHROPIC_API_KEY");
    }
    else if (ch == "4") {
        cfg.provider = "ollama";
        cfg.model = "llama3.1";
        cfg.customHost = "localhost";
        cfg.customPath = "/v1/chat/completions";
        cfg.port = 11434;
        cfg.useHttps = false;
        cfg.sendTopP = true;
        cfg.pauseMs = 0;
    }
    else {
        cfg.provider = "openrouter";
        cfg.model = "google/gemma-4-31b-it:free";
        cfg.customHost = "openrouter.ai";
        cfg.customPath = "/api/v1/chat/completions";
        cfg.sendTopP = true;
        cfg.pauseMs = 2500;
        envKey = getenv("OPENROUTER_API_KEY");
    }
    cout << "Идентификатор модели [Enter для '" << cfg.model << "']: ";
    string m;
    getline(cin, m);
    if (!trim(m).empty()) cfg.model = trim(m);
    if (cfg.provider != "ollama") {
        if (envKey && string(envKey).size() > 0) {
            cfg.apiKey = envKey;
            cout << "API-ключ загружен из переменной окружения.\n";
        }
        else {
            cout << "Введите API-ключ: ";
            getline(cin, cfg.apiKey);
            cfg.apiKey = trim(cfg.apiKey);
        }
    }
    cout << "Температура (0.0-1.0) [Enter для 0.30]: ";
    string tStr;
    getline(cin, tStr);
    if (!trim(tStr).empty()) {
        try { cfg.temperature = clamp(stod(trim(tStr)), 0.0, 1.0); }
        catch (...) {}
    }
    return cfg;
}

MelodyInput readUserMelody() {
    MelodyInput input;
    cout << "\n=== Ввод параметров исходной мелодии ===\n";
    cout << "Название композиции: ";
    getline(cin, input.title);
    input.title = trim(input.title);
    if (input.title.empty()) input.title = "Untitled";
    while (true) {
        cout << "Тональность (напр. Am, C, Dm, G, F#m, Bb): ";
        getline(cin, input.key);
        input.key = trim(input.key);
        int tpc = 0; bool isMin = false;
        if (parseKeySignature(input.key, tpc, isMin)) break;
        cout << "Ошибка: введите корректную тональность.\n";
    }
    while (true) {
        cout << "Темп в BPM (40-240): ";
        string line; getline(cin, line);
        try {
            input.bpm = stoi(trim(line));
            if (input.bpm >= 40 && input.bpm <= 240) break;
        }
        catch (...) {}
        cout << "Ошибка: введите целое число от 40 до 240.\n";
    }
    while (true) {
        cout << "Музыкальный размер (4/4, 3/4, 6/8): ";
        getline(cin, input.timeSignature);
        input.timeSignature = trim(input.timeSignature);
        if (timeSignatureToBarTicks(input.timeSignature) > 0) break;
        cout << "Ошибка: поддерживаются только 4/4, 3/4, 6/8.\n";
    }
    while (true) {
        cout << "Жанр (pop-punk, lo-fi, indie-rock, acoustic, jazz-pop и др.): ";
        getline(cin, input.genre);
        input.genre = trim(input.genre);
        if (!input.genre.empty()) break;
        cout << "Ошибка: укажите жанр.\n";
    }
    while (true) {
        cout << "Введите мелодию с длительностями через '|' (2-16 тактов):\n"
            << "Пример (4/4 Am): | E4:1/4 G4:1/4 A4:1/4 B4:1/4 | C5:1/4 B4:1/4 A4:1/4 G4:1/4 | F4:1/4 A4:1/4 C5:1/4 B4:1/4 | E4:1/4 G4:1/4 B4:1/4 E4:1/4 |\n> ";
        string line; getline(cin, line);
        input.melodyBars = splitBars(line);
        ValidationReport mv = validateMelody(input);
        if (mv.isOk()) break;
        cout << "Ошибка валидации мелодии:\n";
        for (const string& m : mv.messages) cout << "  - " << m << "\n";
    }
    return input;
}

struct ModeStats {
    int runs = 0;
    int passed = 0;
    int passedFirstTry = 0;
    int passedAfterRetry = 0;
    int totalAttempts = 0;
    int totalRetriedSteps = 0;
    int totalStepsExecuted = 0;
    int errDuration = 0;
    int errKey = 0;
    int errBass = 0;
    int errBarSync = 0;
    int errSyntaxOther = 0;
    int totalErrors = 0;
    long long totalLatencyMs = 0;

    void add(const PipelineRunResult& r, bool isChain) {
        runs++;
        if (r.success) {
            passed++;
            if (r.passedAfterRetry) passedAfterRetry++;
            else passedFirstTry++;
        }
        totalAttempts += r.totalAttempts;
        totalRetriedSteps += r.retriedSteps;
        if (isChain) {
            totalStepsExecuted += (r.step1Attempts > 0 ? 1 : 0) +
                (r.step2Attempts > 0 ? 1 : 0) +
                (r.step3Attempts > 0 ? 1 : 0);
        }
        errDuration += r.report.errDuration;
        errKey += r.report.errKey;
        errBass += r.report.errBass;
        errBarSync += r.report.errBarSync;
        errSyntaxOther += r.report.errSyntaxOther;
        totalErrors += r.report.errorCount;
        totalLatencyMs += r.totalLatencyMs;
    }
};

void runBatchExperiment(const ApiConfig& cfg) {
    // Предварительная проверка связи с API (чтобы не тратить время при HTTP 401/402/404)
    cout << "\n[Проверка подключения к " << cfg.model << "...]\n";
    ApiResponse ping = callLlmApi(cfg, u8"Ответь одним словом: OK");
    if (!ping.ok) {
        cout << "\n[ОШИБКА ПОДКЛЮЧЕНИЯ] Не удалось достучаться до модели '" << cfg.model << "':\n"
            << "  " << ping.errorMessage << "\n"
            << "Проверьте идентификатор модели, баланс/ключ API и запустите снова.\n";
        return;
    }
    cout << "[OK] Модель отвечает (" << ping.latencyMs << " мс). Запускаем пакетный эксперимент.\n";

    auto dataset = getBenchmarkDataset15();
    int runsPerMelody = 2;
    cout << "Количество повторных прогонов на каждую мелодию [Enter для 2]: ";
    string rStr;
    getline(cin, rStr);
    if (!trim(rStr).empty()) {
        try { runsPerMelody = clamp(stoi(trim(rStr)), 1, 5); }
        catch (...) {}
    }

    string safeModel = cfg.model;
    for (char& c : safeModel) if (!isalnum(static_cast<unsigned char>(c))) c = '_';
    string seriesTag = cfg.provider + "_" + safeModel;
    string blindDir = "protocols/blind_" + seriesTag;
    fs::create_directories("protocols/audio");
    fs::create_directories(blindDir);

    string csvPath = "protocols/benchmark_" + seriesTag + ".csv";
    string summaryPath = "protocols/summary_" + seriesTag + ".csv";
    string sampleReqPath = "protocols/sample_request_" + seriesTag + ".json";

    ofstream csv(csvPath);
    csv << "provider,endpoint,model,mode,test_id,title,genre,key,time_sig,bars,run,"
        << "temperature,top_p_sent,max_tokens,attempts,step1_attempts,step2_attempts,step3_attempts,"
        << "retried_steps,passed_after_retry,syntax_ok,bars_ok,chords_ok,key_ok,bass_ok,drums_ok,dynamics_ok,"
        << "err_duration,err_key,err_bass,err_bars,err_other,total_errors,passed,midi_file,wav_file,latency_ms\n";

    ModeStats stSingle, stNoRetry, stWithFix;
    vector<ListeningItem> validClips;
    bool sampleSaved = false;

    auto recordMode = [&](const string& modeName, size_t idx, int run, const MelodyInput& m,
        const PipelineRunResult& res, ModeStats& stats, bool isChain) {
            saveToFile("protocols/" + seriesTag + "_" + modeName + "_t" + to_string(idx + 1) +
                "_r" + to_string(run) + ".txt", res.protocolLog);
            if (!sampleSaved && !res.sampleRequestJson.empty()) {
                saveToFile(sampleReqPath, res.sampleRequestJson);
                sampleSaved = true;
            }
            string midiFile, wavFile;
            if (res.success) {
                string base = "protocols/audio/" + seriesTag + "_" + modeName +
                    "_t" + to_string(idx + 1) + "_r" + to_string(run);
                midiFile = base + ".mid";
                wavFile = base + ".wav";
                exportToMidi(midiFile, m, res.arrangement);
                exportToWav(wavFile, m, res.arrangement);
                validClips.push_back({ cfg.provider, cfg.model, modeName, static_cast<int>(idx + 1),
                                      run, m.title, m.genre, m.key, m.bpm, m.timeSignature, midiFile, wavFile });
            }
            stats.add(res, isChain);
            cout << "  " << left << setw(15) << modeName << ": "
                << (res.success ? "PASS" : "FAIL")
                << " (err=" << res.report.errorCount << ", calls=" << res.totalAttempts
                << ", " << res.totalLatencyMs << " ms)\n";
            csv << cfg.provider << ",\"" << getEndpointUrl(cfg) << "\"," << cfg.model << ","
                << modeName << "," << (idx + 1) << ",\"" << m.title << "\"," << m.genre << ","
                << m.key << "," << m.timeSignature << "," << m.melodyBars.size() << "," << run << ","
                << fixed << setprecision(2) << cfg.temperature << "," << formatLoggedTopP(cfg) << ","
                << cfg.maxTokens << "," << res.totalAttempts << ","
                << res.step1Attempts << "," << res.step2Attempts << "," << res.step3Attempts << ","
                << res.retriedSteps << "," << (res.passedAfterRetry ? 1 : 0) << ","
                << res.report.hasValidSyntax << "," << res.report.isBarCountSynced << ","
                << res.report.areChordsValid << "," << res.report.isKeyCompliant << ","
                << res.report.isBassValid << "," << res.report.isDrumsValid << ","
                << res.report.isDynamicsValid << ","
                << res.report.errDuration << "," << res.report.errKey << ","
                << res.report.errBass << "," << res.report.errBarSync << ","
                << res.report.errSyntaxOther << "," << res.report.errorCount << ","
                << (res.success ? 1 : 0) << ",\"" << midiFile << "\",\"" << wavFile << "\","
                << res.totalLatencyMs << "\n";
            csv.flush();
        };

    for (size_t i = 0; i < dataset.size(); ++i) {
        const auto& m = dataset[i];
        for (int run = 1; run <= runsPerMelody; ++run) {
            cout << "\n[Тест " << (i + 1) << "/" << dataset.size() << " - " << m.title
                << ", прогон " << run << "/" << runsPerMelody << "]\n";
            PipelineRunResult sRes = runSinglePromptPipeline(cfg, m);
            recordMode("single", i, run, m, sRes, stSingle, false);

            PipelineRunResult cnRes = runChainedPipeline(cfg, m, 1, false);
            recordMode("chain_no_retry", i, run, m, cnRes, stNoRetry, true);

            PipelineRunResult cfRes = runChainedPipeline(cfg, m, MAX_CORRECTION_RETRIES, false);
            recordMode("chain_with_fix", i, run, m, cfRes, stWithFix, true);
        }
    }

    ofstream sumOut(summaryPath);
    sumOut << "provider,endpoint,model,mode,runs,passed,pass_rate_pct,passed_first_try,"
        << "passed_after_retry,total_errors,avg_errors_per_run,avg_api_calls,"
        << "err_duration,err_key,err_bass,err_bars,err_other,avg_latency_ms\n";
    auto writeSummaryRow = [&](const string& modeName, const ModeStats& st) {
        double passPct = st.runs > 0 ? (100.0 * st.passed / st.runs) : 0.0;
        double avgErr = st.runs > 0 ? (static_cast<double>(st.totalErrors) / st.runs) : 0.0;
        double avgCalls = st.runs > 0 ? (static_cast<double>(st.totalAttempts) / st.runs) : 0.0;
        double avgLat = st.runs > 0 ? (static_cast<double>(st.totalLatencyMs) / st.runs) : 0.0;
        sumOut << cfg.provider << ",\"" << getEndpointUrl(cfg) << "\"," << cfg.model << ","
            << modeName << "," << st.runs << "," << st.passed << ","
            << fixed << setprecision(1) << passPct << ","
            << st.passedFirstTry << "," << st.passedAfterRetry << ","
            << st.totalErrors << "," << setprecision(2) << avgErr << "," << avgCalls << ","
            << st.errDuration << "," << st.errKey << "," << st.errBass << ","
            << st.errBarSync << "," << st.errSyntaxOther << "," << setprecision(0) << avgLat << "\n";
        };
    writeSummaryRow("single", stSingle);
    writeSummaryRow("chain_no_retry", stNoRetry);
    writeSummaryRow("chain_with_fix", stWithFix);

    // Генерация по-настоящему слепого набора аудиофайлов (CLIP_001.wav без указания режима в имени!)
    mt19937 rng(20261213u);
    shuffle(validClips.begin(), validClips.end(), rng);
    string evalPath = "protocols/listening_eval_sheet_" + seriesTag + ".csv";
    string keyPath = "protocols/listening_blind_key_" + seriesTag + ".csv";
    ofstream evalOut(evalPath);
    ofstream keyOut(keyPath);
    evalOut << "clip_id,blind_wav,blind_mid,title,genre,key,bpm,time_sig,listener_name,knew_mode,score_1_5,comment\n";
    keyOut << "clip_id,provider,model,mode,test_id,run,wav_file,midi_file,blind_wav\n";
    for (size_t i = 0; i < validClips.size(); ++i) {
        ostringstream cid;
        cid << "CLIP_" << setw(3) << setfill('0') << (i + 1);
        const auto& it = validClips[i];
        string bWav = blindDir + "/" + cid.str() + ".wav";
        string bMid = blindDir + "/" + cid.str() + ".mid";
        error_code ec;
        fs::copy_file(it.wavFile, bWav, fs::copy_options::overwrite_existing, ec);
        fs::copy_file(it.midiFile, bMid, fs::copy_options::overwrite_existing, ec);
        evalOut << cid.str() << ",\"" << bWav << "\",\"" << bMid << "\",\""
            << it.title << "\"," << it.genre << "," << it.key << "," << it.bpm << ","
            << it.timeSig << ",,no,,\n";
        keyOut << cid.str() << "," << it.provider << "," << it.model << "," << it.mode << ","
            << it.testId << "," << it.run << ",\"" << it.wavFile << "\",\"" << it.midiFile << "\",\"" << bWav << "\"\n";
    }

    cout << "\nИтоги эксперимента сохранены:\n"
        << "  - Сырые прогоны:          " << csvPath << "\n"
        << "  - Сводная таблица:        " << summaryPath << "\n"
        << "  - Пример тела запроса:    " << sampleReqPath << "\n"
        << "  - Слепые аудиофайлы:      " << blindDir << "/ (CLIP_001.wav ...)\n"
        << "  - Лист прослушивания:     " << evalPath << "\n"
        << "  - Ключ слепого теста:     " << keyPath << "\n";
}

int main(int argc, char* argv[]) {
#ifdef _WIN32
    SetConsoleCP(65001);
    SetConsoleOutputCP(65001);
#endif
    setlocale(LC_ALL, ".UTF-8");

    if (argc > 1 && string(argv[1]) == "--selftest") {
        return runValidatorSelfTest();
    }

    cout << "=================================================================\n";
    cout << "  Music LLM Assistant v3.1 (C++17 | REST API | MIDI & WAV Export)\n";
    cout << "=================================================================\n";
    cout << "Выберите режим работы:\n"
        << "  1) Автоматическая аранжировка своей мелодии через LLM API\n"
        << "  2) Пакетный воспроизводимый эксперимент (3 режима x 15 мелодий x N прогонов)\n"
        << "  3) Автотест валидатора, UTF-8 границ и экспортера MIDI/WAV (офлайн)\n> ";
    string mode;
    getline(cin, mode);
    mode = trim(mode);

    if (mode == "3") {
        return runValidatorSelfTest();
    }

    ApiConfig cfg = readApiConfig();
    if (mode == "2") {
        runBatchExperiment(cfg);
        return 0;
    }

    MelodyInput input = readUserMelody();
    PipelineRunResult res = runChainedPipeline(cfg, input, MAX_CORRECTION_RETRIES, true);
    saveToFile("last_run_protocol.txt", res.protocolLog);

    if (res.success) {
        string tableTxt = buildArrangementTableText(input, res.arrangement);
        cout << "\n" << tableTxt;
        saveToFile("arrangement_result.txt", tableTxt);
        bool midiOk = exportToMidi("arrangement_result.mid", input, res.arrangement);
        bool wavOk = exportToWav("arrangement_result.wav", input, res.arrangement);
        cout << "======================================================================\n";
        if (midiOk) cout << "[MIDI] Экспортирован Standard MIDI File: arrangement_result.mid ("
            << fs::file_size("arrangement_result.mid") << " байт)\n";
        if (wavOk) cout << "[WAV]  Синтезировано аудиопревью: arrangement_result.wav ("
            << (fs::file_size("arrangement_result.wav") / 1024) << " КБ)\n";
        cout << "[ФАЙЛ] Текстовая партитура сохранена в arrangement_result.txt\n";
        cout << "Аранжировка успешно завершена!\n";
    }
    else {
        printValidationReport(res.report);
        cout << "\n[ОТКЛОНЕНО] Аранжировка НЕ прошла валидацию (ошибок: " << res.report.errorCount << ").\n";
        cout << "Экспорт MIDI/WAV и сохранение валидной партитуры заблокированы.\n";
        cout << "Подробный журнал сохранен в last_run_protocol.txt.\n";
        return 1;
    }
    return 0;
}