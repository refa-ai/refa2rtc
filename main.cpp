
#include <iostream>
#include <fstream>
#include <thread>
#include <vector>
#include <map>
#include <random>
#include <filesystem>
#include <chrono>
#include <atomic>
#include <mutex>

#include "httplib.h"
#include "json.hpp"

extern "C" {
#include "sqlite3.h"
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
}

using json = nlohmann::json;

// ===================== CONFIG =====================
struct Config {
    std::string database = "cameras.db";
    int http_port = 8080;
    int record_segment_sec = 900;
    std::string output_path = "/var/records";
    int restream_port = 1935;
};

// ===================== ID GENERATOR =====================
std::string gen_id() {
    static const char* hex = "0123456789abcdef";
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<> dis(0, 15);
    std::string id;
    id.reserve(24);
    for (int i = 0; i < 24; i++) id.push_back(hex[dis(gen)]);
    return id;
}

// ===================== DB WRAPPER =====================
struct DB {
    sqlite3* conn = nullptr;
    DB(const std::string& path) {
        if (sqlite3_open(path.c_str(), &conn) != SQLITE_OK) {
            throw std::runtime_error("cannot open db");
        }
        const char* create_sql =
            "CREATE TABLE IF NOT EXISTS cameras("
            "id TEXT PRIMARY KEY,"
            "name TEXT,"
            "rtsp_url_main TEXT,"
            "rtsp_url_sub TEXT,"
            "restream_enabled INT,"
            "restream_source TEXT,"
            "output_path TEXT"
            ");";
        char* err = nullptr;
        sqlite3_exec(conn, create_sql, nullptr, nullptr, &err);
        if (err) sqlite3_free(err);
    }
    ~DB() { if (conn) sqlite3_close(conn); }

    void insert_or_update_camera(const std::string& id, const std::string& name,
                                 const std::string& main, const std::string& sub,
                                 bool restream_enabled, const std::string& src,
                                 const std::string& out) {
        const char* sql =
            "INSERT INTO cameras(id,name,rtsp_url_main,rtsp_url_sub,restream_enabled,restream_source,output_path) "
            "VALUES(?,?,?,?,?,?,?) "
            "ON CONFLICT(id) DO UPDATE SET "
            "name=excluded.name, rtsp_url_main=excluded.rtsp_url_main, "
            "rtsp_url_sub=excluded.rtsp_url_sub, restream_enabled=excluded.restream_enabled, "
            "restream_source=excluded.restream_source, output_path=excluded.output_path;";
        sqlite3_stmt* st;
        sqlite3_prepare_v2(conn, sql, -1, &st, nullptr);
        sqlite3_bind_text(st, 1, id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 3, main.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 4, sub.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 5, restream_enabled ? 1 : 0);
        sqlite3_bind_text(st, 6, src.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 7, out.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
};

// ===================== IMPORT FROM JSON =====================
void import_cameras_from_json(DB &db, const std::string &json_file) {
    std::ifstream ifs(json_file);
    if (!ifs.is_open()) return;
    json j; ifs >> j;
    if (!j.is_array()) return;

    for (auto &cam : j) {
        std::string id;
        if (cam.contains("id") && cam["id"].is_string()) id = cam["id"];
        else id = gen_id();
        std::string name = cam.value("name", "Camera");
        std::string rtsp_main = cam.value("rtsp_url_main", "");
        std::string rtsp_sub  = cam.value("rtsp_url_sub", "");
        bool restream_enabled = cam.value("restream_enabled", false);
        std::string restream_source = cam.value("restream_source", "main");
        std::string output_path = cam.value("output_path", "/var/records");

        db.insert_or_update_camera(id, name, rtsp_main, rtsp_sub,
                                   restream_enabled, restream_source,
                                   output_path);

        std::cout << "Imported: " << name << " id=" << id << "\n";
    }
}

// ===================== MAIN =====================
int main() {
    Config cfg;
    DB db(cfg.database);

    // импортируем cameras.json
    import_cameras_from_json(db, "cameras.json");

    std::cout << "Server started. API and workers not fully implemented in this demo.\n";
    return 0;
}
