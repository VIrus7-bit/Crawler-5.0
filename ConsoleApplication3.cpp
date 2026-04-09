#define CURL_STATICLIB
#include <iostream>
#include <string>
#include <set>
#include <queue>
#include <regex>
#include <thread>
#include <mutex>
#include <fstream>
#include <sstream>
#include <vector>
#include <map>
#include <algorithm>
#include <chrono>
#include <atomic>
#include <cctype>
#include <memory>

#include <curl/curl.h>
#include <libpq-fe.h>
#include "httplib.h"

#ifdef _WIN32
#include <windows.h>
#endif

// ----------------------------------------------------------------------
// Глобальные переменные (настраиваются из config.ini)
// ----------------------------------------------------------------------
std::queue<std::pair<std::string, int>> urlQueue;   // <url, depth>
std::set<std::string> visited;
std::mutex mtx;
std::atomic<bool> stopWorkers{ false };
PGconn* conn = nullptr;
int MAX_DEPTH = 3;
int MAX_PAGES_LIMIT = 5000;
int MAX_QUEUE_SIZE = 20000;
int DB_BATCH_SLEEP_MS = 1;

// ----------------------------------------------------------------------
// Класс Config (без изменений)
// ----------------------------------------------------------------------
class Config {
private:
    std::map<std::string, std::string> values;
public:
    Config(const std::string& filename) {
        std::ifstream file(filename);
        if (!file.is_open()) {
            std::cerr << "Warning: cannot open " << filename << ", using defaults\n";
            return;
        }
        std::string line;
        while (std::getline(file, line)) {
            if (line.empty() || line[0] == '#') continue;
            size_t eq = line.find('=');
            if (eq != std::string::npos) {
                std::string key = line.substr(0, eq);
                std::string val = line.substr(eq + 1);
                key.erase(0, key.find_first_not_of(" \t\r\n"));
                key.erase(key.find_last_not_of(" \t\r\n") + 1);
                val.erase(0, val.find_first_not_of(" \t\r\n"));
                val.erase(val.find_last_not_of(" \t\r\n") + 1);
                values[key] = val;
            }
        }
    }

    std::string get(const std::string& key, const std::string& def = "") const {
        auto it = values.find(key);
        return (it != values.end()) ? it->second : def;
    }

    int getInt(const std::string& key, int def = 0) const {
        std::string val = get(key, "");
        if (val.empty()) return def;
        try { return std::stoi(val); }
        catch (...) { return def; }
    }
};

// ----------------------------------------------------------------------
// 1. Настройка кодировки консоли Windows
// ----------------------------------------------------------------------
void setupConsole() {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    system("chcp 65001 > nul");
#endif
}

// ----------------------------------------------------------------------
// 2. Функции работы с БД
// ----------------------------------------------------------------------
bool executeSQL(const std::string& sql, const std::string& errorMsg) {
    PGresult* res = PQexec(conn, sql.c_str());
    bool success = (PQresultStatus(res) == PGRES_COMMAND_OK);
    if (!success) {
        std::string err = PQerrorMessage(conn);
        if (err.find("already exists") == std::string::npos)
            std::cerr << errorMsg << ": " << err << std::endl;
    }
    PQclear(res);
    return success;
}

bool tableExists(const std::string& tableName) {
    std::string sql = "SELECT EXISTS (SELECT 1 FROM information_schema.tables WHERE table_name = '" + tableName + "')";
    PGresult* res = PQexec(conn, sql.c_str());
    if (PQresultStatus(res) != PGRES_TUPLES_OK) {
        PQclear(res);
        return false;
    }
    bool exists = (PQgetvalue(res, 0, 0)[0] == 't');
    PQclear(res);
    return exists;
}

void initDatabase() {
    std::cout << "\n=== Creating database tables ===\n";
    std::string sqlPages =
        "CREATE TABLE IF NOT EXISTS pages ("
        "    id SERIAL PRIMARY KEY,"
        "    url TEXT UNIQUE NOT NULL,"
        "    title TEXT"
        ")";
    executeSQL(sqlPages, "Error creating 'pages' table");
    std::cout << "  Table 'pages' ready\n";

    std::string sqlWords =
        "CREATE TABLE IF NOT EXISTS words ("
        "    id SERIAL PRIMARY KEY,"
        "    word TEXT UNIQUE NOT NULL"
        ")";
    executeSQL(sqlWords, "Error creating 'words' table");
    std::cout << "  Table 'words' ready\n";

    std::string sqlPageWords =
        "CREATE TABLE IF NOT EXISTS page_words ("
        "    page_id INTEGER REFERENCES pages(id) ON DELETE CASCADE,"
        "    word_id INTEGER REFERENCES words(id) ON DELETE CASCADE,"
        "    count INTEGER DEFAULT 1,"
        "    PRIMARY KEY(page_id, word_id)"
        ")";
    executeSQL(sqlPageWords, "Error creating 'page_words' table");
    std::cout << "  Table 'page_words' ready\n";

    std::vector<std::string> indexes = {
        "CREATE INDEX IF NOT EXISTS idx_words_word ON words(word)",
        "CREATE INDEX IF NOT EXISTS idx_page_words_page ON page_words(page_id)",
        "CREATE INDEX IF NOT EXISTS idx_page_words_word ON page_words(word_id)",
        "CREATE INDEX IF NOT EXISTS idx_pages_url ON pages(url)"
    };
    for (const auto& idx : indexes)
        executeSQL(idx, "Index creation warning");
    std::cout << "  Indexes ready\n";
    std::cout << "=== Database ready! ===\n\n";
}

int getPageId(const std::string& url, const std::string& title) {
    char* escapedUrl = PQescapeLiteral(conn, url.c_str(), url.length());
    if (!escapedUrl) return -1;
    char* escapedTitle = nullptr;
    if (!title.empty())
        escapedTitle = PQescapeLiteral(conn, title.c_str(), title.length());

    std::string q = "INSERT INTO pages(url,title) VALUES(" +
        std::string(escapedUrl) + "," +
        (escapedTitle ? std::string(escapedTitle) : "NULL") +
        ") ON CONFLICT(url) DO UPDATE SET title=EXCLUDED.title RETURNING id";

    PGresult* res = PQexec(conn, q.c_str());
    PQfreemem(escapedUrl);
    if (escapedTitle) PQfreemem(escapedTitle);

    if (PQresultStatus(res) != PGRES_TUPLES_OK) {
        PQclear(res);
        return -1;
    }
    int id = atoi(PQgetvalue(res, 0, 0));
    PQclear(res);
    return id;
}

int getWordId(const std::string& word) {
    if (word.empty()) return -1;
    char* escapedWord = PQescapeLiteral(conn, word.c_str(), word.length());
    if (!escapedWord) return -1;

    std::string q = "INSERT INTO words(word) VALUES(" +
        std::string(escapedWord) +
        ") ON CONFLICT(word) DO NOTHING RETURNING id";

    PGresult* res = PQexec(conn, q.c_str());
    int id = -1;
    if (PQresultStatus(res) == PGRES_TUPLES_OK && PQntuples(res) > 0) {
        id = atoi(PQgetvalue(res, 0, 0));
        PQclear(res);
    }
    else {
        PQclear(res);
        std::string selectQ = "SELECT id FROM words WHERE word = " + std::string(escapedWord);
        res = PQexec(conn, selectQ.c_str());
        if (PQresultStatus(res) == PGRES_TUPLES_OK && PQntuples(res) > 0)
            id = atoi(PQgetvalue(res, 0, 0));
        PQclear(res);
    }
    PQfreemem(escapedWord);
    return id;
}

void saveWordFrequency(int pageId, const std::map<std::string, int>& freq) {
    if (pageId <= 0) return;
    for (const auto& pair : freq) {
        const std::string& word = pair.first;
        int count = pair.second;
        int wordId = getWordId(word);
        if (wordId <= 0) continue;

        std::string q = "INSERT INTO page_words(page_id,word_id,count) VALUES(" +
            std::to_string(pageId) + "," +
            std::to_string(wordId) + "," +
            std::to_string(count) +
            ") ON CONFLICT(page_id,word_id) DO UPDATE SET count = page_words.count + EXCLUDED.count";

        PGresult* res = PQexec(conn, q.c_str());
        if (PQresultStatus(res) != PGRES_COMMAND_OK)
            std::cerr << "SQL error in saveWordFrequency: " << PQerrorMessage(conn) << std::endl;
        PQclear(res);

        // Пауза между записями (настраивается в config.ini)
        if (DB_BATCH_SLEEP_MS > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(DB_BATCH_SLEEP_MS));
    }
}

// ----------------------------------------------------------------------
// 3. Парсинг HTML
// ----------------------------------------------------------------------
std::string extractTitle(const std::string& html) {
    std::regex titleRegex("<title[^>]*>(.*?)</title>", std::regex::icase);
    std::smatch match;
    if (std::regex_search(html, match, titleRegex) && match.size() > 1)
        return match[1].str();
    return "No title";
}

std::map<std::string, int> extractWordsWithFrequency(const std::string& html) {
    std::map<std::string, int> freq;
    std::string cleanHtml = std::regex_replace(html, std::regex("<script[^>]*>.*?</script>", std::regex::icase), "");
    cleanHtml = std::regex_replace(cleanHtml, std::regex("<style[^>]*>.*?</style>", std::regex::icase), "");
    cleanHtml = std::regex_replace(cleanHtml, std::regex("<[^>]*>"), " ");

    std::regex wordRegex("[A-Za-zА-Яа-я]+");
    for (auto i = std::sregex_iterator(cleanHtml.begin(), cleanHtml.end(), wordRegex);
        i != std::sregex_iterator(); ++i) {
        std::string word = (*i)[0];
        for (char& c : word) {
            if (c >= 'A' && c <= 'Z') c = c + 32;
            else if (c >= 'А' && c <= 'Я') c = c + 32;
        }
        if (word.length() > 2)
            freq[word]++;
    }
    return freq;
}

// ----------------------------------------------------------------------
// 4. Скачивание и извлечение ссылок
// ----------------------------------------------------------------------
size_t WriteCallback(void* contents, size_t size, size_t nmemb, std::string* data) {
    size_t totalSize = size * nmemb;
    data->append((char*)contents, totalSize);
    return totalSize;
}

std::string download(const std::string& url) {
    CURL* curl = curl_easy_init();
    if (!curl) return "";
    std::string buffer;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buffer);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0 (compatible; WebCrawler/1.0)");
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);

    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK)
        buffer.clear();
    curl_easy_cleanup(curl);
    return buffer;
}

void extractLinks(const std::string& html, const std::string& baseUrl, int currentDepth) {
    if (currentDepth >= MAX_DEPTH) return;

    std::regex linkRegex("<a[^>]+href=[\"']([^\"']+)[\"']", std::regex::icase);
    for (auto i = std::sregex_iterator(html.begin(), html.end(), linkRegex);
        i != std::sregex_iterator(); ++i) {
        std::string link = (*i)[1];
        if (link.empty()) continue;

        // Удаляем фрагмент (#...)
        size_t hashPos = link.find('#');
        if (hashPos != std::string::npos)
            link = link.substr(0, hashPos);
        if (link.empty()) continue;

        // Преобразование относительных ссылок в абсолютные
        if (link.find("http") != 0 && link.find("//") != 0) {
            if (link[0] == '/') {
                size_t pos = baseUrl.find('/', 8);
                if (pos != std::string::npos)
                    link = baseUrl.substr(0, pos) + link;
                else
                    link = baseUrl + link;
            }
            else if (link.find("./") == 0) {
                link = baseUrl + link.substr(1);
            }
            else if (link.find("../") != 0) {
                std::string baseDir = baseUrl;
                if (baseDir.back() != '/') {
                    size_t lastSlash = baseDir.find_last_of('/');
                    if (lastSlash != std::string::npos && lastSlash > 7)
                        baseDir = baseDir.substr(0, lastSlash + 1);
                    else
                        baseDir += '/';
                }
                link = baseDir + link;
            }
        }

        // Только http/https
        if (link.find("http://") != 0 && link.find("https://") != 0)
            continue;

        std::lock_guard<std::mutex> lock(mtx);
        if (!visited.count(link) && visited.size() < MAX_PAGES_LIMIT && urlQueue.size() < MAX_QUEUE_SIZE) {
            urlQueue.push({ link, currentDepth + 1 });
        }
    }
}

// ----------------------------------------------------------------------
// 5. Рабочий поток краулера
// ----------------------------------------------------------------------
void worker() {
    while (!stopWorkers) {
        std::string url;
        int depth;
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (urlQueue.empty()) break;
            auto front = urlQueue.front();
            url = front.first;
            depth = front.second;
            urlQueue.pop();
            if (visited.count(url)) continue;
            visited.insert(url);
        }

        std::cout << "Scanning depth=" << depth << " : " << url << std::endl;
        std::string html = download(url);
        if (html.empty()) continue;

        extractLinks(html, url, depth);

        std::string title = extractTitle(html);
        if (title.empty()) title = "No title";

        int pageId = getPageId(url, title);
        if (pageId <= 0) continue;

        auto freq = extractWordsWithFrequency(html);
        saveWordFrequency(pageId, freq);

        std::cout << "  Title: " << title << std::endl;
        std::cout << "  Words indexed: " << freq.size() << std::endl;
        std::cout << "  Queue size: " << urlQueue.size() << std::endl;
        std::cout << "  Pages indexed: " << visited.size() << "/" << MAX_PAGES_LIMIT << std::endl;

        if (visited.size() >= MAX_PAGES_LIMIT) {
            stopWorkers = true;
            break;
        }
    }
}

void startCrawler(const std::string& startUrl, int threads) {
    urlQueue.push({ startUrl, 1 });
    std::vector<std::thread> th;
    for (int i = 0; i < threads; ++i)
        th.emplace_back(worker);
    for (auto& t : th)
        if (t.joinable())
            t.join();
    std::cout << "Crawling finished. Indexed " << visited.size() << " pages.\n";
}

// ----------------------------------------------------------------------
// 6. HTTP-сервер
// ----------------------------------------------------------------------
void startServer(int port) {
    httplib::Server svr;

    svr.Get("/", [](const httplib::Request&, httplib::Response& res) {
        std::string html = R"(
<!DOCTYPE html>
<html>
<head>
    <meta charset="UTF-8">
    <title>Search Engine</title>
    <style>
        body { font-family: Arial, sans-serif; margin: 50px; text-align: center; }
        h1 { color: #333; }
        input[type="text"] { width: 500px; padding: 10px; font-size: 16px; }
        input[type="submit"] { padding: 10px 20px; font-size: 16px; cursor: pointer; background: #007bff; color: white; border: none; border-radius: 5px; }
        input[type="submit"]:hover { background: #0056b3; }
        .container { margin-top: 100px; }
    </style>
</head>
<body>
    <div class="container">
        <h1>Search Engine</h1>
        <form action="/search" method="get">
            <input type="text" name="query" placeholder="Enter search query..." autocomplete="off">
            <input type="submit" value="Search">
        </form>
    </div>
</body>
</html>
)";
        res.set_content(html, "text/html; charset=UTF-8");
        });

    svr.Get("/search", [](const httplib::Request& req, httplib::Response& res) {
        if (!req.has_param("query")) {
            res.set_content("No query parameter", "text/plain; charset=UTF-8");
            return;
        }
        std::string rawQuery = req.get_param_value("query");
        if (rawQuery.empty()) {
            res.set_content("Empty query", "text/plain; charset=UTF-8");
            return;
        }

        std::vector<std::string> words;
        std::stringstream ss(rawQuery);
        std::string w;
        while (ss >> w && words.size() < 4) {
            std::string clean;
            for (char c : w) {
                if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
                    clean += c;
            }
            if (!clean.empty()) {
                for (char& c : clean)
                    if (c >= 'A' && c <= 'Z') c = c + 32;
                words.push_back(clean);
            }
        }
        if (words.empty()) {
            res.set_content("No valid words", "text/plain; charset=UTF-8");
            return;
        }

        std::string sql = "SELECT p.url, p.title, SUM(pw.count) AS relevance "
            "FROM pages p "
            "JOIN page_words pw ON p.id = pw.page_id "
            "JOIN words w ON w.id = pw.word_id "
            "WHERE w.word IN (";
        for (size_t i = 0; i < words.size(); ++i) {
            if (i > 0) sql += ", ";
            char* esc = PQescapeLiteral(conn, words[i].c_str(), words[i].length());
            sql += esc;
            PQfreemem(esc);
        }
        sql += ") GROUP BY p.id, p.url, p.title "
            "ORDER BY relevance DESC LIMIT 50";

        PGresult* r = PQexec(conn, sql.c_str());
        if (PQresultStatus(r) != PGRES_TUPLES_OK) {
            res.set_content("Search error", "text/plain; charset=UTF-8");
            PQclear(r);
            return;
        }

        std::stringstream html;
        html << R"(
<!DOCTYPE html>
<html>
<head>
    <meta charset="UTF-8">
    <title>Search Results</title>
    <style>
        body { font-family: Arial, sans-serif; margin: 20px; }
        .result { margin-bottom: 20px; padding: 10px; border-bottom: 1px solid #eee; }
        .title { font-size: 18px; }
        .title a { color: #1a0dab; text-decoration: none; }
        .url { color: #006621; font-size: 14px; margin-top: 5px; }
        .relevance { color: #808080; font-size: 12px; margin-top: 5px; }
        .container { max-width: 800px; margin: 0 auto; }
        .search-box { margin-bottom: 30px; padding: 20px; background: #f5f5f5; border-radius: 8px; }
        input[type="text"] { width: 500px; padding: 8px; }
        input[type="submit"] { padding: 8px 16px; cursor: pointer; background: #007bff; color: white; border: none; border-radius: 4px; }
        input[type="submit"]:hover { background: #0056b3; }
    </style>
</head>
<body>
    <div class="container">
        <div class="search-box">
            <form action="/search" method="get">
                <input type="text" name="query" value=\")" << rawQuery << R"(">
                <input type="submit" value="Search">
            </form>
        </div>
        <h2>Results for: )" << rawQuery << R"(</h2>
)";

        int rows = PQntuples(r);
        if (rows == 0) {
            html << "<p>No results found. Try different words.</p>";
        }
        else {
            for (int i = 0; i < rows; ++i) {
                std::string url = PQgetvalue(r, i, 0);
                std::string title = PQgetvalue(r, i, 1);
                std::string relevance = PQgetvalue(r, i, 2);
                html << "<div class='result'>"
                    << "<div class='title'><a href='" << url << "' target='_blank'>" << title << "</a></div>"
                    << "<div class='url'>" << url << "</div>"
                    << "<div class='relevance'>Relevance: " << relevance << "</div>"
                    << "</div>";
            }
        }
        html << R"(
    </div>
</body>
</html>
)";
        PQclear(r);
        res.set_content(html.str(), "text/html; charset=UTF-8");
        });

    std::cout << "\n========================================" << std::endl;
    std::cout << "   SERVER RUNNING!" << std::endl;
    std::cout << "   Open: http://localhost:" << port << std::endl;
    std::cout << "========================================" << std::endl;
    svr.listen("localhost", port);
}

// ----------------------------------------------------------------------
// 7. Главная функция
// ----------------------------------------------------------------------
int main() {
    setupConsole();
    std::cout << "========================================\n";
    std::cout << "   Web Crawler with Search Engine\n";
    std::cout << "========================================\n";

    curl_global_init(CURL_GLOBAL_ALL);

    Config cfg("config.ini");
    std::string url = cfg.get("url");
    std::string connStr = cfg.get("conn");
    int threads = cfg.getInt("threads", 4);
    int port = cfg.getInt("port", 8080);
    MAX_DEPTH = cfg.getInt("max_depth", 3);
    MAX_PAGES_LIMIT = cfg.getInt("max_pages", 5000);
    MAX_QUEUE_SIZE = cfg.getInt("max_queue_size", 20000);
    DB_BATCH_SLEEP_MS = cfg.getInt("db_batch_sleep_ms", 1);

    if (url.empty() || connStr.empty()) {
        std::cerr << "Error: missing 'url' or 'conn' in config.ini\n";
        curl_global_cleanup();
        return 1;
    }

    std::cout << "\nConfiguration:\n";
    std::cout << "  Start URL: " << url << "\n";
    std::cout << "  Threads: " << threads << "\n";
    std::cout << "  Server port: " << port << "\n";
    std::cout << "  Max depth: " << MAX_DEPTH << "\n";
    std::cout << "  Max pages limit: " << MAX_PAGES_LIMIT << "\n";
    std::cout << "  Max queue size: " << MAX_QUEUE_SIZE << "\n";
    std::cout << "  DB batch sleep (ms): " << DB_BATCH_SLEEP_MS << "\n";

    conn = PQconnectdb(connStr.c_str());
    if (PQstatus(conn) != CONNECTION_OK) {
        std::cerr << "Database connection error: " << PQerrorMessage(conn) << std::endl;
        curl_global_cleanup();
        return 1;
    }
    std::cout << "  Database: connected\n";

    initDatabase();

    std::thread crawlerThread([&]() {
        startCrawler(url, threads);
        });
    crawlerThread.detach();

    startServer(port);

    PQfinish(conn);
    curl_global_cleanup();
    return 0;
}