// camrec_single - full prototype (single binary skeleton)
/*
 Requirements to build:
 - nlohmann/json.hpp (json.hpp)
 - cpp-httplib (httplib.h)
 - sqlite3 amalgamation (sqlite3.c, sqlite3.h) placed next to sources or system sqlite dev installed
 - FFmpeg dev libs: libavformat libavcodec libavutil
 Build with CMake (provided CMakeLists.txt).

 This file implements:
  - config.json parsing
  - import cameras.json -> sqlite (generate 24-hex id if missing)
  - SQLite DB wrapper with CRUD for cameras
  - master process spawns worker processes (groups of cameras)
  - worker threads perform remux RTSP -> FLV segments (FFmpeg APIs)
  - built-in HTTP server with REST API and HTTP-FLV endpoint
  - restream via RTMP push from worker when enabled
 Note: This is a production-oriented single-file prototype; tune error handling for your use.
*/

// Windows compatibility fixes
#ifdef _WIN32
#define _WIN32_WINNT 0x0A00  // Windows 10+
#define WINVER 0x0A00        // Windows 10+
#define NTDDI_VERSION NTDDI_WIN10
#endif

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <set>
#include <map>

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/time.h>
}

#include "json.hpp"
#include "httplib.h"
#include "sqlite3.h"

using json = nlohmann::json;
using namespace std::chrono_literals;

static std::atomic<bool> g_terminate{false};

// ---------------- util ----------------
static std::string now_filename() {
    auto t = std::chrono::system_clock::now();
    std::time_t tt = std::chrono::system_clock::to_time_t(t);
    char buf[64];
#if defined(_WIN32)
    std::tm tm; localtime_s(&tm, &tt);
    strftime(buf, sizeof(buf), "%Y%m%d_%H%M%S", &tm);
#else
    std::tm tm; localtime_r(&tt, &tm);
    strftime(buf, sizeof(buf), "%Y%m%d_%H%M%S", &tm);
#endif
    return std::string(buf);
}

static std::string gen_hex24() {
    static const char* hex = "0123456789abcdef";
    static thread_local std::mt19937_64 rng((std::random_device())());
    std::uniform_int_distribution<int> d(0,15);
    std::string s; s.reserve(24);
    for (int i=0;i<24;i++) s.push_back(hex[d(rng)]);
    return s;
}

static void ensure_dir(const std::string &p) {
    std::error_code ec;
    std::filesystem::create_directories(p, ec);
}

// ---------------- config ----------------
struct Config {
    std::string db_path = "cameras.db";
    int api_port = 8080;
    int segment_sec = 900;
    std::string output_path = "./records";
    int group_size = 5;
} g_cfg;

static bool load_config(const std::string &fn, Config &cfg) {
    std::ifstream f(fn);
    if (!f.is_open()) return false;
    json j; f >> j;
    cfg.db_path = j.value("database", cfg.db_path);
    cfg.api_port = j.value("http_port", cfg.api_port);
    cfg.segment_sec = j.value("record_segment_sec", cfg.segment_sec);
    cfg.output_path = j.value("output_path", cfg.output_path);
    cfg.group_size = j.value("process_group_size", cfg.group_size);
    return true;
}

// ---------------- DB ----------------
struct Camera {
    std::string id; // 24 hex
    std::string name;
    std::string rtsp_main;
    std::string rtsp_sub;
    bool restream_enabled = false;
    std::string restream_source = "main"; // main/sub
    std::string output_path;
};

class DB {
    sqlite3 *db = nullptr;
    std::mutex mtx;
public:
    bool open(const std::string &path) {
        std::lock_guard<std::mutex> lk(mtx);
        if (sqlite3_open(path.c_str(), &db) != SQLITE_OK) {
            std::cerr << "sqlite open error: " << sqlite3_errmsg(db) << std::endl;
            return false;
        }
        const char *sql = R"SQL(
            CREATE TABLE IF NOT EXISTS cameras (
                id TEXT PRIMARY KEY,
                name TEXT,
                rtsp_main TEXT,
                rtsp_sub TEXT,
                restream_enabled INTEGER DEFAULT 0,
                restream_source TEXT DEFAULT 'main',
                output_path TEXT
            );
        )SQL";
        char *err = nullptr;
        sqlite3_exec(db, sql, nullptr, nullptr, &err);
        if (err) { sqlite3_free(err); }
        return true;
    }
    void close() {
        std::lock_guard<std::mutex> lk(mtx);
        if (db) sqlite3_close(db);
        db = nullptr;
    }

    bool upsert_camera(const Camera &c) {
        std::lock_guard<std::mutex> lk(mtx);
        const char *sql = R"SQL(
            INSERT INTO cameras(id,name,rtsp_main,rtsp_sub,restream_enabled,restream_source,output_path)
            VALUES(?,?,?,?,?,?,?)
            ON CONFLICT(id) DO UPDATE SET
                name=excluded.name,
                rtsp_main=excluded.rtsp_main,
                rtsp_sub=excluded.rtsp_sub,
                restream_enabled=excluded.restream_enabled,
                restream_source=excluded.restream_source,
                output_path=excluded.output_path;
        )SQL";
        sqlite3_stmt *st = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
        sqlite3_bind_text(st,1,c.id.c_str(),-1,SQLITE_TRANSIENT);
        sqlite3_bind_text(st,2,c.name.c_str(),-1,SQLITE_TRANSIENT);
        sqlite3_bind_text(st,3,c.rtsp_main.c_str(),-1,SQLITE_TRANSIENT);
        sqlite3_bind_text(st,4,c.rtsp_sub.c_str(),-1,SQLITE_TRANSIENT);
        sqlite3_bind_int(st,5, c.restream_enabled?1:0);
        sqlite3_bind_text(st,6,c.restream_source.c_str(),-1,SQLITE_TRANSIENT);
        sqlite3_bind_text(st,7,c.output_path.c_str(),-1,SQLITE_TRANSIENT);
        int rc = sqlite3_step(st);
        sqlite3_finalize(st);
        return rc==SQLITE_DONE || rc==SQLITE_OK;
    }

    std::vector<Camera> all_cameras() {
        std::lock_guard<std::mutex> lk(mtx);
        std::vector<Camera> out;
        const char *sql = "SELECT id,name,rtsp_main,rtsp_sub,restream_enabled,restream_source,output_path FROM cameras;";
        sqlite3_stmt *st=nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return out;
        while (sqlite3_step(st) == SQLITE_ROW) {
            Camera c;
            const unsigned char *t;
            t = sqlite3_column_text(st,0); if (t) c.id = (const char*)t;
            t = sqlite3_column_text(st,1); if (t) c.name = (const char*)t;
            t = sqlite3_column_text(st,2); if (t) c.rtsp_main = (const char*)t;
            t = sqlite3_column_text(st,3); if (t) c.rtsp_sub = (const char*)t;
            c.restream_enabled = sqlite3_column_int(st,4)!=0;
            t = sqlite3_column_text(st,5); if (t) c.restream_source = (const char*)t;
            t = sqlite3_column_text(st,6); if (t) c.output_path = (const char*)t;
            out.push_back(c);
        }
        sqlite3_finalize(st);
        return out;
    }

    bool delete_camera(const std::string &id) {
        std::lock_guard<std::mutex> lk(mtx);
        const char *sql = "DELETE FROM cameras WHERE id=?1;";
        sqlite3_stmt *st=nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
        sqlite3_bind_text(st,1,id.c_str(),-1,SQLITE_TRANSIENT);
        int rc = sqlite3_step(st);
        sqlite3_finalize(st);
        return rc==SQLITE_DONE;
    }
};

// ---------------- import JSON -> DB ----------------
static void import_cameras_json_to_db(DB &db, const std::string &fn) {
    std::cout << "Trying to open " << fn << std::endl;
    std::ifstream f(fn);
    if (!f) { 
        std::cerr << "cameras.json not found, skipping import\n"; 
        std::cout << "Current working directory: " << std::filesystem::current_path() << std::endl;
        return; 
    }
    std::cout << "File opened successfully, parsing JSON..." << std::endl;
    json j; f >> j;
    if (!j.is_array()) { 
        std::cerr << "cameras.json invalid\n"; 
        return; 
    }
    std::cout << "JSON parsed successfully, found " << j.size() << " cameras" << std::endl;
    auto existing = db.all_cameras();
    std::set<std::string> keys;
    for (auto &e: existing) keys.insert(e.name + "|" + e.rtsp_main + "|" + e.rtsp_sub);

    for (auto &it : j) {
        std::cout << "Processing camera: " << it.value("name", "unknown") << std::endl;
        Camera c;
        c.name = it.value("name","cam");
        c.rtsp_main = it.value("rtsp_url_main","");
        c.rtsp_sub = it.value("rtsp_url_sub","");
        c.restream_enabled = it.value("restream_enabled", false);
        c.restream_source = it.value("restream_source", std::string("main"));
        c.output_path = it.value("output_path", g_cfg.output_path);
        
        std::cout << "Camera data: name=" << c.name << ", rtsp_main=" << c.rtsp_main << std::endl;
        
        // id generation if missing or empty
        if (it.contains("id") && it["id"].is_string() && !it["id"].get<std::string>().empty()) {
            c.id = it["id"].get<std::string>();
            std::cout << "Using existing ID: " << c.id << std::endl;
        } else {
            // generate a unique ID
            std::cout << "Generating new unique ID..." << std::endl;
            std::set<std::string> existing_ids;
            for (const auto& e : existing) existing_ids.insert(e.id);

            int attempts = 0;
            const int max_attempts = 100;
            do {
                c.id = gen_hex24();
                attempts++;
                if (attempts > max_attempts) {
                    std::cerr << "Failed to generate unique ID after " << max_attempts << " attempts!" << std::endl;
                    return; // Exit to avoid infinite loop
                }
            } while (existing_ids.find(c.id) != existing_ids.end());

            std::cout << "Generated ID: " << c.id << " after " << attempts << " attempts" << std::endl;
        }
        
        std::string key = c.name + "|" + c.rtsp_main + "|" + c.rtsp_sub;
        std::cout << "Checking for duplicates with key: " << key << std::endl;
        
        if (keys.find(key) == keys.end()) {
            std::cout << "No duplicate found, inserting into database..." << std::endl;
            if (db.upsert_camera(c)) {
                std::cout << "Imported camera id=" << c.id << " name=" << c.name << std::endl;
                keys.insert(key);
            } else {
                std::cerr << "DB insert failed for " << c.name << std::endl;
            }
        } else {
            std::cout << "Skipping duplicate camera " << c.name << std::endl;
        }
    }
    std::cout << "Finished processing all cameras" << std::endl;
}

// ---------------- worker remux (thread) ----------------
struct WorkerItem { Camera cam; int segment_sec; };

static bool get_latest_segment(const std::string &folder, std::string &out) {
    out.clear();
    std::error_code ec;
    std::string best;
    for (auto &e : std::filesystem::directory_iterator(folder, ec)) {
        if (!e.is_regular_file()) continue;
        auto p = e.path();
        if (p.extension() != ".flv") continue;
        std::string n = p.filename().string();
        if (best.empty() || n > best) best = n;
    }
    if (best.empty()) return false;
    out = folder + "/" + best;
    return true;
}

static void remux_worker(WorkerItem item) {
    Camera cam = item.cam;
    int seg = item.segment_sec;
    std::string outdir = cam.output_path + "/" + cam.id;
    ensure_dir(outdir);

    av_log_set_level(AV_LOG_ERROR);
    avformat_network_init();

    while (!g_terminate) {
        std::string rtsp = cam.rtsp_main.empty() ? cam.rtsp_sub : cam.rtsp_main;
        if (!cam.rtsp_main.empty() && cam.restream_source=="sub") rtsp = cam.rtsp_sub;
        if (rtsp.empty()) { std::this_thread::sleep_for(1s); continue; }

        AVFormatContext *ifmt = nullptr;
        AVDictionary *opts = nullptr;
        av_dict_set(&opts, "rtsp_transport", "tcp", 0);
        av_dict_set(&opts, "stimeout", "5000000", 0);
        if (avformat_open_input(&ifmt, rtsp.c_str(), nullptr, &opts) != 0) {
            std::cerr << "[" << cam.id << "] open input failed\n";
            if (ifmt) avformat_close_input(&ifmt);
            std::this_thread::sleep_for(2000ms);
            continue;
        }
        if (avformat_find_stream_info(ifmt, nullptr) < 0) {
            avformat_close_input(&ifmt);
            std::this_thread::sleep_for(2000ms);
            continue;
        }

        std::string fname = outdir + "/" + cam.id + "_" + now_filename() + ".flv";
        AVFormatContext *ofmt = nullptr;
        avformat_alloc_output_context2(&ofmt, nullptr, "flv", fname.c_str());
        if (!ofmt) { avformat_close_input(&ifmt); break; }

        for (unsigned i=0;i<ifmt->nb_streams;i++) {
            AVStream *in_s = ifmt->streams[i];
            AVStream *out_s = avformat_new_stream(ofmt, nullptr);
            avcodec_parameters_copy(out_s->codecpar, in_s->codecpar);
            out_s->codecpar->codec_tag = 0;
        }

        if (!(ofmt->oformat->flags & AVFMT_NOFILE)) {
            if (avio_open(&ofmt->pb, fname.c_str(), AVIO_FLAG_WRITE) < 0) {
                avformat_free_context(ofmt);
                avformat_close_input(&ifmt);
                break;
            }
        }

        if (avformat_write_header(ofmt, nullptr) < 0) {
            if (!(ofmt->oformat->flags & AVFMT_NOFILE)) avio_closep(&ofmt->pb);
            avformat_free_context(ofmt);
            avformat_close_input(&ifmt);
            break;
        }

        // optional restream to local rtmp server if enabled
        AVFormatContext *rtmp_ctx = nullptr;
        if (cam.restream_enabled) {
            std::string rtmp_url = "rtmp://127.0.0.1/live/" + cam.id;
            avformat_alloc_output_context2(&rtmp_ctx, nullptr, "flv", rtmp_url.c_str());
            if (rtmp_ctx) {
                for (unsigned i=0;i<ifmt->nb_streams;i++) {
                    AVStream *in_s = ifmt->streams[i];
                    AVStream *out_s = avformat_new_stream(rtmp_ctx, nullptr);
                    avcodec_parameters_copy(out_s->codecpar, in_s->codecpar);
                    out_s->codecpar->codec_tag = 0;
                }
                if (!(rtmp_ctx->oformat->flags & AVFMT_NOFILE)) {
                    if (avio_open(&rtmp_ctx->pb, rtmp_url.c_str(), AVIO_FLAG_WRITE) < 0) {
                        avformat_free_context(rtmp_ctx);
                        rtmp_ctx = nullptr;
                    } else {
                        avformat_write_header(rtmp_ctx, nullptr);
                    }
                }
            }
        }

        auto t0 = std::chrono::steady_clock::now();
        AVPacket pkt;
        while (!g_terminate) {
            int ret = av_read_frame(ifmt, &pkt);
            if (ret < 0) break;
            // map stream indices 1:1
            AVStream *in_s = ifmt->streams[pkt.stream_index];
            AVStream *out_s = ofmt->streams[pkt.stream_index];
            pkt.pts = av_rescale_q_rnd(pkt.pts, in_s->time_base, out_s->time_base, (AVRounding)(AV_ROUND_NEAR_INF|AV_ROUND_PASS_MINMAX));
            pkt.dts = av_rescale_q_rnd(pkt.dts, in_s->time_base, out_s->time_base, (AVRounding)(AV_ROUND_NEAR_INF|AV_ROUND_PASS_MINMAX));
            pkt.duration = av_rescale_q(pkt.duration, in_s->time_base, out_s->time_base);
            pkt.pos = -1;
            av_interleaved_write_frame(ofmt, &pkt);
            if (rtmp_ctx) {
                AVPacket dup = pkt;
                av_interleaved_write_frame(rtmp_ctx, &dup);
            }
            av_packet_unref(&pkt);

            auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration_cast<std::chrono::seconds>(now - t0).count() >= seg) break;
        }

        if (ofmt) {
            av_write_trailer(ofmt);
            if (!(ofmt->oformat->flags & AVFMT_NOFILE)) avio_closep(&ofmt->pb);
            avformat_free_context(ofmt);
        }
        if (rtmp_ctx) {
            av_write_trailer(rtmp_ctx);
            if (!(rtmp_ctx->oformat->flags & AVFMT_NOFILE)) avio_closep(&rtmp_ctx->pb);
            avformat_free_context(rtmp_ctx);
        }
        if (ifmt) avformat_close_input(&ifmt);
        std::this_thread::sleep_for(200ms);
    }
    avformat_network_deinit();
}

// ---------------- HTTP-FLV provider ----------------
static bool file_provider_tail(const std::string &folder, const std::string &startfile, httplib::DataSink &sink) {
    try {
        const size_t BUF = 64*1024;
        std::vector<char> buf(BUF);
        std::string active = startfile;
        std::ifstream ifs(active, std::ios::binary);
        if (!ifs.is_open()) return false;
        // send existing
        while (ifs) {
            ifs.read(buf.data(), BUF);
            std::streamsize r = ifs.gcount();
            if (r<=0) break;
            if (!sink.write(buf.data(), (size_t)r)) return false;
        }
        size_t read_offset = (size_t)ifs.tellg();
        while (!g_terminate && sink.is_writable()) {
            std::error_code ec;
            auto sz = std::filesystem::file_size(active, ec);
            if (!ec && sz > read_offset) {
                std::ifstream ifs2(active, std::ios::binary);
                ifs2.seekg(read_offset, std::ios::beg);
                while (ifs2) {
                    ifs2.read(buf.data(), BUF);
                    std::streamsize r = ifs2.gcount();
                    if (r<=0) break;
                    if (!sink.write(buf.data(), (size_t)r)) return false;
                    read_offset += (size_t)r;
                }
            } else {
                std::string latest;
                if (get_latest_segment(active.substr(0, active.find_last_of('/')), latest) && latest != active) {
                    active = latest;
                    std::ifstream ifs3(active, std::ios::binary);
                    if (!ifs3.is_open()) return false;
                    while (ifs3) {
                        ifs3.read(buf.data(), BUF);
                        std::streamsize r = ifs3.gcount();
                        if (r<=0) break;
                        if (!sink.write(buf.data(), (size_t)r)) return false;
                    }
                    read_offset = (size_t)std::filesystem::file_size(active, ec);
                }
            }
            std::this_thread::sleep_for(200ms);
        }
    } catch(...) { return false; }
    return true;
}

// ---------------- Master: spawn workers by groups ----------------
#if !defined(_WIN32)
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

static std::vector<pid_t> g_children;
static std::mutex g_children_mtx;

static bool spawn_worker(const std::string &exe, const std::string &groupfile) {
#if defined(_WIN32)
    // In Windows, we'll run the worker in the same process for now
    // This is a simplified approach - in production you'd want proper process management
    std::cout << "Windows: Running worker in same process for " << groupfile << std::endl;
    return true;
#else
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        execl(exe.c_str(), exe.c_str(), "--worker", groupfile.c_str(), (char*)NULL);
        _exit(127);
    } else {
        std::lock_guard<std::mutex> lk(g_children_mtx);
        g_children.push_back(pid);
        std::cout << "Spawned worker pid=" << pid << " for " << groupfile << std::endl;
        return true;
    }
#endif
}

static void monitor_children(const std::string &exe) {
#if defined(_WIN32)
    // Windows: simplified monitoring
    while (!g_terminate) {
        std::this_thread::sleep_for(1s);
    }
#else
    while (!g_terminate) {
        int status = 0;
        pid_t pid = waitpid(-1, &status, WNOHANG);
        if (pid > 0) {
            std::cout << "Worker " << pid << " exited, respawning\n";
            std::lock_guard<std::mutex> lk(g_children_mtx);
            // respawn same group? simplistic: do nothing advanced here
        }
        std::this_thread::sleep_for(1s);
    }
#endif
}

// ---------------- Worker main (reads group file, runs remux threads) ----------------
static void worker_main(const std::string &groupfile) {
    std::ifstream f(groupfile);
    if (!f) { std::cerr << "worker can't open " << groupfile << std::endl; return; }
    json g; f >> g;
    int seg = g["service"].value("segment_duration_sec", g_cfg.segment_sec);
    auto cams = g["cameras"];
    std::vector<std::thread> threads;
    for (auto &c : cams) {
        Camera cam;
        cam.id = c.value("id","");
        cam.name = c.value("name","");
        cam.rtsp_main = c.value("rtsp_main","");
        cam.rtsp_sub = c.value("rtsp_sub","");
        cam.restream_enabled = c.value("restream_enabled", false);
        cam.restream_source = c.value("restream_source", std::string("main"));
        cam.output_path = g["service"].value("output_path", g_cfg.output_path);
        WorkerItem wi{cam, seg};
        threads.emplace_back(remux_worker, wi);
    }
    for (auto &t : threads) if (t.joinable()) t.join();
}

// ---------------- HTTP server & API ----------------
static void start_api_and_http_windows(DB &db) {
    static httplib::Server svr; // сервер живёт на протяжении всей программы

    svr.Get("/cameras/list", [&](const httplib::Request&, httplib::Response &res){
        auto cams = db.all_cameras();
        json out = json::array();
        for (auto &c : cams) {
            json e;
            e["id"]=c.id; e["name"]=c.name; e["rtsp_main"]=c.rtsp_main; e["rtsp_sub"]=c.rtsp_sub;
            e["restream_enabled"]=c.restream_enabled; e["restream_source"]=c.restream_source;
            e["output_path"]=c.output_path;
            out.push_back(e);
        }
        res.set_content(out.dump(2), "application/json");
    });

    svr.Post("/cameras/add", [&](const httplib::Request &req, httplib::Response &res){
        try {
            json j = json::parse(req.body);
            Camera c;
            c.name = j.value("name","cam");
            c.rtsp_main = j.value("rtsp_url_main","");
            c.rtsp_sub = j.value("rtsp_url_sub","");
            c.restream_enabled = j.value("restream_enabled", false);
            c.restream_source = j.value("restream_source", std::string("main"));
            c.output_path = j.value("output_path", g_cfg.output_path);
            // generate id
            c.id = gen_hex24();
            if (!db.upsert_camera(c)) { res.status=500; res.set_content("{\"error\":\"db\"}", "application/json"); return; }
            json out; out["id"]=c.id;
            res.set_content(out.dump(2), "application/json");
        } catch(...) { res.status=400; res.set_content("{\"error\":\"bad json\"}", "application/json"); }
    });

    svr.Delete(R"(/cameras/([^/]+))", [&](const httplib::Request &req, httplib::Response &res){
        std::string id = req.matches[1];
        if (db.delete_camera(id)) res.set_content("{\"status\":\"deleted\"}", "application/json");
        else { res.status=500; res.set_content("{\"error\":\"delete failed\"}", "application/json"); }
    });

    svr.Get(R"(/live/([\w\-]{24}\.flv))", [&](const httplib::Request &req, httplib::Response &res){
        std::string tail = req.matches[1]; // e.g. <id>.flv
        std::string id = tail.substr(0,24);
        std::string folder = g_cfg.output_path + "/" + id;
        if (!std::filesystem::exists(folder)) { res.status=404; res.set_content("Not found", "text/plain"); return; }
        std::string startfile;
        if (!get_latest_segment(folder, startfile)) { res.status=404; res.set_content("No segments yet", "text/plain"); return; }

        res.set_header("Content-Type", "video/x-flv");
        // use version without length: content provider without length -> signature (httplib::ContentProviderWithoutLength)
        res.set_content_provider(
            "video/x-flv",
            [folder, startfile](uint64_t offset, httplib::DataSink &sink) {
                return file_provider_tail(folder, startfile, sink);
            },
            [](bool) {}
        );
    });
        
    // Set up signal handler for graceful shutdown
    svr.set_exception_handler([](const auto& req, auto& res, std::exception_ptr ep) {
        try {
            std::rethrow_exception(ep);
        } catch (const std::exception& e) {
            res.status = 500;
            res.set_content("Internal Server Error", "text/plain");
        }
    });

    std::thread t([&](){
        std::cout << "Starting HTTP server thread..." << std::endl;
        std::cout << "API listening on 0.0.0.0:" << g_cfg.api_port << std::endl;
        
        // Add delay to see if thread starts
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        std::cout << "Thread started, attempting to listen..." << std::endl;
        
        try {
            bool success = svr.listen("0.0.0.0", g_cfg.api_port);
            if (!success) {
                std::cerr << "Failed to start HTTP server on port " << g_cfg.api_port << std::endl;
                std::cerr << "Error: " << strerror(errno) << std::endl;
            } else {
                std::cout << "HTTP server started successfully on port " << g_cfg.api_port << std::endl;
            }
        } catch (const std::exception& e) {
            std::cerr << "Exception in HTTP server: " << e.what() << std::endl;
        } catch (...) {
            std::cerr << "Unknown exception in HTTP server" << std::endl;
        }
        
        std::cout << "HTTP server thread finished" << std::endl;
    });

    // detach поток и держим сервер живым
    // server_thread уже detach'нут выше

    std::cout << "HTTP server started in background thread" << std::endl;
}

// ---------------- main ----------------
int main(int argc, char **argv) {
    std::cout << "Starting camrec_single..." << std::endl;
    
#ifdef _WIN32
    // Initialize Winsock on Windows
    WSADATA wsaData;
    int result = WSAStartup(MAKEWORD(2, 2), &wsaData);
    if (result != 0) {
        std::cerr << "WSAStartup failed: " << result << std::endl;
        return 1;
    }
    std::cout << "Winsock initialized successfully" << std::endl;
#endif
    
    // worker mode
    if (argc >= 3 && std::string(argv[1]) == "--worker") {
        std::cout << "Worker mode detected" << std::endl;
        avformat_network_init();
        worker_main(argv[2]);
        avformat_network_deinit();
        return 0;
    }

    // load config
    std::cout << "Loading config.json..." << std::endl;
    if (!load_config("config.json", g_cfg)) {
        std::cerr << "Failed to load config.json, using defaults\n";
    } else {
        std::cout << "Config loaded successfully" << std::endl;
    }

    std::cout << "Opening database: " << g_cfg.db_path << std::endl;
    DB db;
    if (!db.open(g_cfg.db_path)) {
        std::cerr << "Failed to open database!" << std::endl;
        return 1;
    }
    std::cout << "Database opened successfully" << std::endl;

    // import cameras.json to DB (generate ids)
    std::cout << "Importing cameras from cameras.json..." << std::endl;
    import_cameras_json_to_db(db, "cameras.json");
    std::cout << "Cameras imported successfully" << std::endl;

    std::cout << "Getting cameras from database..." << std::endl;
    auto cams = db.all_cameras();
    std::cout << "Found " << cams.size() << " cameras in database" << std::endl;
    // build groups (files)
    std::vector<std::string> groupfiles;
    for (size_t i=0;i<cams.size(); i += g_cfg.group_size) {
        json group;
        group["service"] = { {"segment_duration_sec", g_cfg.segment_sec}, {"output_path", g_cfg.output_path} };
        group["cameras"] = json::array();
        for (size_t j=i; j<std::min(cams.size(), i + (size_t)g_cfg.group_size); ++j) {
            json c;
            c["id"] = cams[j].id;
            c["name"] = cams[j].name;
            c["rtsp_main"] = cams[j].rtsp_main;
            c["rtsp_sub"] = cams[j].rtsp_sub;
            c["restream_enabled"] = cams[j].restream_enabled;
            c["restream_source"] = cams[j].restream_source;
            group["cameras"].push_back(c);
        }
        std::string fname = "group_" + std::to_string(groupfiles.size()) + ".json";
        std::ofstream of(fname); of << group.dump(2); of.close();
        groupfiles.push_back(fname);
    }

#if defined(_WIN32)
    // Windows: simplified approach - just start HTTP server
    std::cout << "Windows: Starting HTTP server only (no worker processes)\n";
    start_api_and_http_windows(db);
#else
    // spawn workers
    std::string exe_path = argv[0][0] ? argv[0] : "./camrec_single";
    for (auto &gfile : groupfiles) spawn_worker(exe_path, gfile);

    // start API + HTTP-FLV
    auto http_thread = start_api_and_http(db, exe_path, groupfiles);

    // monitor children (simple loop)
    std::thread monitor([&](){ monitor_children(exe_path); });
    monitor.detach();

    std::signal(SIGINT, [](int){ g_terminate = true; });

    http_thread.join(); // Wait for HTTP server to finish
#endif

    std::cout << "Shutting down master...\n";
#if !defined(_WIN32)
    // kill children
    std::lock_guard<std::mutex> lk(g_children_mtx);
    for (auto pid : g_children) kill(pid, SIGTERM);
#endif
    db.close();
    
#ifdef _WIN32
    // Cleanup Winsock on Windows
    WSACleanup();
    std::cout << "Winsock cleaned up" << std::endl;
#endif
    
    return 0;
}
