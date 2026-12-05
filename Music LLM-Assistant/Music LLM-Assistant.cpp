#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <cctype>
#include <clocale>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

using namespace std;

// Исходные данные мелодии от пользователя
struct MelodyInput {
    string title;
    string key;
    int bpm = 120;
    string timeSignature;
    string genre;
    vector<string> melodyBars;
};

// Сгенерированные слои аранжировки
struct Arrangement {
    vector<string> chordsBars;
    vector<string> bassBars;
    vector<string> drumsBars;
    string dynamicsNote;
};

// Отчет автоматической валидации ответа LLM
struct ValidationReport {
    bool hasValidSyntax = true;
    bool isBarCountSynced = true;
    bool areChordsValid = true;
    int errorCount = 0;
    vector<string> messages;
};

// Удаление пробелов и управляющих символов по краям строки
string trim(const string& str) {
    size_t start = 0;
    while (start < str.size() && isspace(static_cast<unsigned char>(str[start]))) {
        start++;
    }
    size_t end = str.size();
    while (end > start && isspace(static_cast<unsigned char>(str[end - 1]))) {
        end--;
    }
    return str.substr(start, end - start);
}

// Разбиение музыкальной строки на вектор непустых тактов по символу '|'
vector<string> splitBars(const string& line) {
    vector<string> bars;
    stringstream ss(line);
    string segment;

    while (getline(ss, segment, '|')) {
        string cleaned = trim(segment);
        if (!cleaned.empty()) {
            bars.push_back(cleaned);
        }
    }
    return bars;
}

// Сборка вектора тактов обратно в строку вида "| bar1 | bar2 |"
string joinBars(const vector<string>& bars) {
    ostringstream oss;
    oss << "|";
    for (const string& bar : bars) {
        oss << " " << bar << " |";
    }
    return oss.str();
}

// Проверка корректности записи одного аккорда (например: Am, F#m7, Bb, G5, Cmaj7, Am/G)
bool isValidChordToken(const string& chord) {
    if (chord.empty()) return false;
    if (chord == "-" || chord == "N.C.") return true;

    // Проверка возможного слэш-аккорда (например, Am/G)
    size_t slashPos = chord.find('/');
    string mainPart = (slashPos == string::npos) ? chord : chord.substr(0, slashPos);
    string bassPart = (slashPos == string::npos) ? "" : chord.substr(slashPos + 1);

    if (mainPart.empty()) return false;

    // Корневая нота: A..G
    char root = mainPart[0];
    if (root < 'A' || root > 'G') return false;

    size_t idx = 1;
    if (idx < mainPart.size() && (mainPart[idx] == '#' || mainPart[idx] == 'b')) {
        idx++;
    }

    // Проверка допустимого суффикса аккорда
    string suffix = mainPart.substr(idx);
    const vector<string> allowedSuffixes = {
        "", "m", "maj", "min", "dim", "aug", "sus2", "sus4",
        "5", "6", "7", "9", "11", "13", "m6", "m7", "m9",
        "maj7", "maj9", "add9", "dim7", "m7b5"
    };
    bool suffixOk = find(allowedSuffixes.begin(), allowedSuffixes.end(), suffix) != allowedSuffixes.end();
    if (!suffixOk) return false;

    // Если есть басовая нота после '/', проверяем её
    if (slashPos != string::npos) {
        if (bassPart.empty() || bassPart[0] < 'A' || bassPart[0] > 'G') return false;
        if (bassPart.size() > 2) return false;
        if (bassPart.size() == 2 && bassPart[1] != '#' && bassPart[1] != 'b') return false;
    }

    return true;
}

// Ввод и валидация исходных параметров мелодии
MelodyInput readUserInput() {
    MelodyInput input;

    cout << "=== Ввод параметров исходной мелодии ===\n";
    cout << "Название композиции: ";
    getline(cin, input.title);
    input.title = trim(input.title);
    if (input.title.empty()) input.title = "Untitled";

    while (true) {
        cout << "Введите мелодию по тактам через '|' (от 2 до 16 тактов)\n";
        cout << "Пример: | E4 G4 A4 B4 | C5 B4 A4 G4 | F4 A4 C5 B4 | E4 G4 B4 E4 |\n> ";
        string melodyLine;
        getline(cin, melodyLine);
        input.melodyBars = splitBars(melodyLine);

        if (input.melodyBars.size() >= 2 && input.melodyBars.size() <= 16) {
            break;
        }
        cout << "Ошибка: необходимо ввести от 2 до 16 непустых тактов.\n";
    }

    while (true) {
        cout << "Тональность (например, Am, C, Dm, G): ";
        getline(cin, input.key);
        input.key = trim(input.key);
        if (!input.key.empty() && isValidChordToken(input.key)) {
            break;
        }
        cout << "Ошибка: введите корректное обозначение тональности (например, Am или C).\n";
    }

    while (true) {
        cout << "Темп в BPM (40-240): ";
        cin >> input.bpm;
        if (cin.fail() || input.bpm < 40 || input.bpm > 240) {
            cin.clear();
            cin.ignore(numeric_limits<streamsize>::max(), '\n');
            cout << "Ошибка: введите целое число от 40 до 240.\n";
        }
        else {
            cin.ignore(numeric_limits<streamsize>::max(), '\n');
            break;
        }
    }

    while (true) {
        cout << "Музыкальный размер (4/4, 3/4, 6/8): ";
        getline(cin, input.timeSignature);
        input.timeSignature = trim(input.timeSignature);
        if (input.timeSignature == "4/4" || input.timeSignature == "3/4" || input.timeSignature == "6/8") {
            break;
        }
        cout << "Ошибка: поддерживаются только размеры 4/4, 3/4 и 6/8.\n";
    }

    while (true) {
        cout << "Жанр аранжировки (например, pop-punk, indie-rock, acoustic, lo-fi): ";
        getline(cin, input.genre);
        input.genre = trim(input.genre);
        if (!input.genre.empty()) break;
        cout << "Ошибка: укажите жанр.\n";
    }

    return input;
}

// Формирование промпта Шага 1: анализ мелодии и гармонизация
string buildStep1Prompt(const MelodyInput& input) {
    ostringstream oss;
    oss << "Ты - профессиональный музыкальный аранжировщик.\n"
        << "Задача (Шаг 1 из 3 - Гармонизация): подбери аккордовую прогрессию строго под исходную мелодию.\n"
        << "Параметры композиции:\n"
        << "- Тональность: " << input.key << "\n"
        << "- Темп: " << input.bpm << " BPM\n"
        << "- Размер: " << input.timeSignature << "\n"
        << "- Жанр: " << input.genre << "\n"
        << "- Количество тактов: " << input.melodyBars.size() << "\n"
        << "- Исходная мелодия: " << joinBars(input.melodyBars) << "\n\n"
        << "Требования к формату ответа:\n"
        << "1. Выведи строго ровно " << input.melodyBars.size() << " тактов, разделенных символом '|'.\n"
        << "2. Используй только стандартные латинские обозначения аккордов (например, Am, F, C, G, E5).\n"
        << "3. Верни строку в формате (без лишних символов перед меткой):\n"
        << "CHORDS: | аккорд1 | аккорд2 | ...\n";
    return oss.str();
}

// Формирование промпта Шага 2: генерация партии баса и ударных
string buildStep2Prompt(const MelodyInput& input, const Arrangement& arr) {
    ostringstream oss;
    oss << "Ты - профессиональный музыкальный аранжировщик.\n"
        << "Задача (Шаг 2 из 3 - Ритм-секция): на основе утвержденной гармонии создай партию бас-гитары и ударных.\n"
        << "Параметры:\n"
        << "- Тональность: " << input.key << ", Темп: " << input.bpm
        << " BPM, Размер: " << input.timeSignature << ", Жанр: " << input.genre << "\n"
        << "- Исходная мелодия: " << joinBars(input.melodyBars) << "\n"
        << "- Утвержденные аккорды: " << joinBars(arr.chordsBars) << "\n\n"
        << "Требования к формату ответа:\n"
        << "1. Каждая дорожка должна содержать ровно " << input.melodyBars.size() << " тактов через '|'.\n"
        << "2. Для баса используй ноты с октавой (например, A2 A2 E2 A2).\n"
        << "3. Для ударных используй обозначения K (бочка), S (малый), H (хэт), C (крэш).\n"
        << "4. Верни строго две строки:\n"
        << "BASS: | такт1 | такт2 | ...\n"
        << "DRUMS: | такт1 | такт2 | ...\n";
    return oss.str();
}

// Формирование промпта Шага 3: динамика и финальная стилистическая проверка
string buildStep3Prompt(const MelodyInput& input, const Arrangement& arr) {
    ostringstream oss;
    oss << "Ты - саунд-продюсер и аранжировщик.\n"
        << "Задача (Шаг 3 из 3 - Финальная полировка): проверь согласованность всех партий и дай краткую инструкцию по динамике, тембрам и переходам.\n"
        << "Текущая партитура (" << input.genre << ", " << input.bpm << " BPM, " << input.key << "):\n"
        << "MELODY: " << joinBars(input.melodyBars) << "\n"
        << "CHORDS: " << joinBars(arr.chordsBars) << "\n"
        << "BASS:   " << joinBars(arr.bassBars) << "\n"
        << "DRUMS:  " << joinBars(arr.drumsBars) << "\n\n"
        << "Верни одну строку с рекомендациями в формате:\n"
        << "DYNAMICS: <краткое описание динамики, инструментов и переходов>\n";
    return oss.str();
}

// Чтение многострочного ответа LLM из консоли (завершение словом END)
string readMultilineResponse() {
    cout << "Вставьте ответ языковой модели. Для завершения ввода введите END на новой строке:\n";
    ostringstream oss;
    string line;
    while (getline(cin, line)) {
        if (trim(line) == "END") {
            break;
        }
        oss << line << "\n";
    }
    return oss.str();
}

// Извлечение значения поля по ключевой метке (CHORDS:, BASS:, DRUMS:, DYNAMICS:)
string extractField(const string& response, const string& prefix) {
    istringstream iss(response);
    string line;
    while (getline(iss, line)) {
        string cleaned = trim(line);
        if (cleaned.rfind(prefix, 0) == 0) {
            return trim(cleaned.substr(prefix.size()));
        }
    }
    return "";
}

// Проверка корректности и синхронизации сгенерированной аранжировки
ValidationReport validateArrangement(const MelodyInput& input, const Arrangement& arr) {
    ValidationReport report;
    size_t expectedBars = input.melodyBars.size();

    if (arr.chordsBars.empty()) {
        report.hasValidSyntax = false;
        report.errorCount++;
        report.messages.push_back("Не найдена строка аккордов (метка CHORDS:).");
    }
    if (arr.bassBars.empty()) {
        report.hasValidSyntax = false;
        report.errorCount++;
        report.messages.push_back("Не найдена строка баса (метка BASS:).");
    }
    if (arr.drumsBars.empty()) {
        report.hasValidSyntax = false;
        report.errorCount++;
        report.messages.push_back("Не найдена строка ударных (метка DRUMS:).");
    }

    if (arr.chordsBars.size() != expectedBars) {
        report.isBarCountSynced = false;
        report.errorCount++;
        report.messages.push_back("Рассинхронизация тактов в аккордах: ожидалось " +
            to_string(expectedBars) + ", получено " +
            to_string(arr.chordsBars.size()) + ".");
    }
    if (arr.bassBars.size() != expectedBars) {
        report.isBarCountSynced = false;
        report.errorCount++;
        report.messages.push_back("Рассинхронизация тактов в басу: ожидалось " +
            to_string(expectedBars) + ", получено " +
            to_string(arr.bassBars.size()) + ".");
    }
    if (arr.drumsBars.size() != expectedBars) {
        report.isBarCountSynced = false;
        report.errorCount++;
        report.messages.push_back("Рассинхронизация тактов в ударных: ожидалось " +
            to_string(expectedBars) + ", получено " +
            to_string(arr.drumsBars.size()) + ".");
    }

    // Поэлементная проверка синтаксиса аккордов в каждом такте
    for (size_t i = 0; i < arr.chordsBars.size(); i++) {
        istringstream barStream(arr.chordsBars[i]);
        string token;
        while (barStream >> token) {
            if (!isValidChordToken(token)) {
                report.areChordsValid = false;
                report.errorCount++;
                report.messages.push_back("Некорректный аккорд '" + token +
                    "' в такте " + to_string(i + 1) + ".");
            }
        }
    }

    return report;
}

// Сохранение текстовых данных в файл
bool saveToFile(const string& filename, const string& content) {
    ofstream out(filename);
    if (!out.is_open()) {
        return false;
    }
    out << content;
    return true;
}

// Формирование выровненной потактовой таблицы аранжировки
string buildArrangementTableText(const MelodyInput& input, const Arrangement& arr) {
    size_t maxBars = max({ input.melodyBars.size(), arr.chordsBars.size(),
                          arr.bassBars.size(), arr.drumsBars.size() });

    vector<size_t> colWidth(maxBars, 6);
    auto updateWidths = [&](const vector<string>& track) {
        for (size_t i = 0; i < track.size(); i++) {
            colWidth[i] = max(colWidth[i], track[i].size());
        }
        };
    updateWidths(input.melodyBars);
    updateWidths(arr.chordsBars);
    updateWidths(arr.bassBars);
    updateWidths(arr.drumsBars);

    auto formatRow = [&](const string& label, const vector<string>& track) {
        ostringstream row;
        row << left << setw(10) << label << "|";
        for (size_t i = 0; i < maxBars; i++) {
            string cell = (i < track.size()) ? track[i] : "---";
            row << " " << left << setw(static_cast<int>(colWidth[i])) << cell << " |";
        }
        return row.str();
        };

    ostringstream oss;
    oss << "============================================================\n";
    oss << "АРАНЖИРОВКА: " << input.title << "\n";
    oss << "Тональность: " << input.key << " | Темп: " << input.bpm
        << " BPM | Размер: " << input.timeSignature << " | Жанр: " << input.genre << "\n";
    oss << "============================================================\n";
    oss << formatRow("MELODY", input.melodyBars) << "\n";
    oss << formatRow("CHORDS", arr.chordsBars) << "\n";
    oss << formatRow("BASS", arr.bassBars) << "\n";
    oss << formatRow("DRUMS", arr.drumsBars) << "\n";
    oss << "------------------------------------------------------------\n";
    if (!arr.dynamicsNote.empty()) {
        oss << "ДИНАМИКА И ПРОДАКШН: " << arr.dynamicsNote << "\n";
    }
    return oss.str();
}

// Вывод итоговой партитуры в консоль
void printArrangementTable(const MelodyInput& input, const Arrangement& arr) {
    cout << "\n" << buildArrangementTableText(input, arr);
}

int main() {
    setlocale(LC_ALL, "Russian");
    SetConsoleCP(1251);
    SetConsoleOutputCP(1251);

    MelodyInput input = readUserInput();
    Arrangement arr;

    // --- ШАГ 1: Гармонизация ---
    string prompt1 = buildStep1Prompt(input);
    saveToFile("prompt_step1.txt", prompt1);
    cout << "\n--- ШАГ 1: ПРОМПТ ДЛЯ ГАРМОНИЗАЦИИ (сохранен в prompt_step1.txt) ---\n";
    cout << prompt1 << "\n";

    while (true) {
        string resp1 = readMultilineResponse();
        string chordsField = extractField(resp1, "CHORDS:");
        arr.chordsBars = splitBars(chordsField);

        bool chordsOk = !arr.chordsBars.empty() && (arr.chordsBars.size() == input.melodyBars.size());
        for (const string& bar : arr.chordsBars) {
            istringstream bs(bar);
            string tok;
            while (bs >> tok) {
                if (!isValidChordToken(tok)) chordsOk = false;
            }
        }

        if (chordsOk) {
            cout << "[OK] Шаг 1 пройден: аккорды корректны и совпадают по числу тактов ("
                << arr.chordsBars.size() << ").\n";
            break;
        }

        cout << "[ВНИМАНИЕ] Ошибка валидации аккордов (ожидалось тактов: "
            << input.melodyBars.size() << ", получено: " << arr.chordsBars.size() << ").\n";
        cout << "Повторить ввод ответа Шага 1? (y/n): ";
        string choice;
        getline(cin, choice);
        if (trim(choice) != "y" && trim(choice) != "Y") {
            break;
        }
    }

    // --- ШАГ 2: Ритм-секция (бас + ударные) ---
    string prompt2 = buildStep2Prompt(input, arr);
    saveToFile("prompt_step2.txt", prompt2);
    cout << "\n--- ШАГ 2: ПРОМПТ ДЛЯ РИТМ-СЕКЦИИ (сохранен в prompt_step2.txt) ---\n";
    cout << prompt2 << "\n";

    string resp2 = readMultilineResponse();
    arr.bassBars = splitBars(extractField(resp2, "BASS:"));
    arr.drumsBars = splitBars(extractField(resp2, "DRUMS:"));

    // --- ШАГ 3: Финальная полировка и динамика ---
    string prompt3 = buildStep3Prompt(input, arr);
    saveToFile("prompt_step3.txt", prompt3);
    cout << "\n--- ШАГ 3: ПРОМПТ ФИНАЛЬНОЙ СБОРКИ (сохранен в prompt_step3.txt) ---\n";
    cout << prompt3 << "\n";

    string resp3 = readMultilineResponse();
    arr.dynamicsNote = extractField(resp3, "DYNAMICS:");

    // Итоговая валидация и вывод результата
    ValidationReport report = validateArrangement(input, arr);
    printArrangementTable(input, arr);

    cout << "\n=== ОТЧЕТ ВАЛИДАЦИИ ===\n";
    cout << "Синтаксис меток:    " << (report.hasValidSyntax ? "OK" : "ОШИБКА") << "\n";
    cout << "Синхронизация тактов: " << (report.isBarCountSynced ? "OK" : "ОШИБКА") << "\n";
    cout << "Валидность аккордов:  " << (report.areChordsValid ? "OK" : "ОШИБКА") << "\n";
    cout << "Всего замечаний:      " << report.errorCount << "\n";

    for (const string& msg : report.messages) {
        cout << " - " << msg << "\n";
    }

    // Сохранение итогового файла аранжировки
    ostringstream finalFile;
    finalFile << buildArrangementTableText(input, arr);
    finalFile << "\nВалидация: ошибок = " << report.errorCount << "\n";
    if (saveToFile("arrangement_result.txt", finalFile.str())) {
        cout << "\nИтоговая партитура сохранена в файл arrangement_result.txt.\n";
    }
    else {
        cout << "\nОшибка при сохранении файла arrangement_result.txt.\n";
    }

    return 0;
}