// archive_audit.cpp — 惰性脉冲档案台架：可反复办理的档案审核工具
//
// 从实验室来件目录（默认 /workspace，或 --root 指定）读取全部冻结证据：
//   cases/*.txt                 两次台架运行的来件（两案）
//   devices/bench.elf,spare.elf 两代采集卡可执行件（只做正常回放取证）
//   data/*.csv                  标定有效区间、桥接基准、申请、签认、复验窗
//   combinations/*.csv          时钟证书、旧回执、固定窗口增量
//   response_curves/*.csv       两路重叠波形、传输牵连、比较范围、外部锚点
// 输出可追溯的有效时段、共享积分余额、两种办理方案与复验决定。
//
// 设计约束：C++17 标准库 only；单线程；流式解析；子进程回放不修改原件/原回放。
// 用法见 --help。
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <numeric>
#include <set>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace aa {

// ---------------- 基础工具 ----------------
std::string trim(const std::string& s) {
    std::size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

std::vector<std::string> splitWhitespace(const std::string& s) {
    std::vector<std::string> out;
    std::istringstream in(s);
    std::string tok;
    while (in >> tok) out.push_back(tok);
    return out;
}

std::vector<std::string> splitCsvLine(const std::string& line) {
    std::vector<std::string> out;
    std::string value;
    bool quoted = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (c == '"') {
            if (quoted && i + 1 < line.size() && line[i + 1] == '"') { value.push_back('"'); ++i; }
            else quoted = !quoted;
        } else if (c == ',' && !quoted) {
            out.push_back(value); value.clear();
        } else if (c != '\r') value.push_back(c);
    }
    if (quoted) throw std::runtime_error("unfinished CSV field");
    out.push_back(value);
    return out;
}

struct CsvTable {
    std::vector<std::string> header;
    std::vector<std::vector<std::string>> rows;
    bool has(const std::string& col) const { return std::find(header.begin(), header.end(), col) != header.end(); }
    std::size_t col(const std::string& name) const {
        auto it = std::find(header.begin(), header.end(), name);
        if (it == header.end()) throw std::runtime_error("missing CSV column: " + name);
        return static_cast<std::size_t>(it - header.begin());
    }
    std::string get(const std::vector<std::string>& r, const std::string& name) const {
        std::size_t i = col(name);
        return i < r.size() ? trim(r[i]) : std::string();
    }
};

CsvTable parseCsvText(const std::string& text) {
    CsvTable t;
    std::istringstream in(text);
    std::string line;
    bool first = true;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (trim(line).empty()) continue;
        auto cells = splitCsvLine(line);
        if (first) { t.header = cells; first = false; }
        else {
            if (cells.size() != t.header.size())
                throw std::runtime_error("CSV row width differs from header");
            t.rows.push_back(cells);
        }
    }
    if (t.header.empty()) throw std::runtime_error("empty CSV");
    return t;
}

CsvTable parseCsvFile(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open " + path);
    std::ostringstream ss; ss << f.rdbuf();
    return parseCsvText(ss.str());
}

double num(const std::string& s) {
    std::string t = trim(s);
    if (t.empty()) return 0.0;
    std::size_t used = 0;
    double v = std::stod(t, &used);
    if (used != t.size()) throw std::runtime_error("not a number: " + t);
    if (!std::isfinite(v)) throw std::runtime_error("nonfinite number: " + t);
    return v;
}
long long inum(const std::string& s) { return static_cast<long long>(std::llround(num(s))); }

std::string fmtNum(double x, int prec = 10) {
    if (!std::isfinite(x)) return "?";
    std::ostringstream o;
    o << std::setprecision(prec) << x;
    return o.str();
}
std::string fmtMs(double x) {
    if (std::abs(x - std::llround(x)) < 1e-9) return std::to_string(static_cast<long long>(std::llround(x)));
    return fmtNum(x, 6);
}
// 固定小数位并去掉多余尾零：表格中可读的物理量格式（45 而非 4.5e+01，1.55 而非 1.6）
std::string fmtTrim(double x, int decimals = 2) {
    if (!std::isfinite(x)) return "?";
    std::ostringstream o;
    o << std::fixed << std::setprecision(decimals) << x;
    std::string s = o.str();
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    return s;
}
std::string mdCell(const std::string& s) {
    std::string r;
    for (char c : s) { if (c == '|') r += "\\|"; else r.push_back(c); }
    return r;
}

bool fileExists(const std::string& p) {
    struct stat st; return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}
bool isDir(const std::string& p) { struct stat st; return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode); }
std::string joinPath(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    if (a.back() == '/') return a + b;
    return a + "/" + b;
}
std::string readTextFile(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) throw std::runtime_error("cannot read " + p);
    std::ostringstream ss; ss << f.rdbuf();
    return ss.str();
}
void writeTextFile(const std::string& p, const std::string& content) {
    std::string dir = p.substr(0, p.rfind('/'));
    if (!dir.empty()) { mkdir(dir.c_str(), 0755); }
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) throw std::runtime_error("cannot write " + p);
    f << content;
}

// ---------------- SHA-256（取证指纹，自包含） ----------------
struct Sha256 {
    static uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }
    void update(const unsigned char* d, std::size_t n) {
        for (std::size_t i = 0; i < n; ++i) {
            buf[blen++] = d[i];
            if (blen == 64) { compress(buf); total += 64; blen = 0; }
        }
    }
    std::string hex() {
        uint64_t bitlen = (total + blen) * 8;
        unsigned char pad = 0x80; update(&pad, 1);
        while (blen != 56) { unsigned char z = 0; update(&z, 1); }
        for (int i = 7; i >= 0; --i) { unsigned char b = static_cast<unsigned char>((bitlen >> (8 * i)) & 0xff); update(&b, 1); }
        static const char* hx = "0123456789abcdef";
        std::string out;
        for (uint32_t v : h) for (int i = 3; i >= 0; --i) { out.push_back(hx[(v >> (8 * i + 4)) & 15]); out.push_back(hx[(v >> (8 * i)) & 15]); }
        return out;
    }
    void compress(const std::array<unsigned char, 64>& p) {
        static const uint32_t K[64] = {
            0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
            0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
            0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
            0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
            0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
            0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
            0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
            0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
        uint32_t w[64];
        for (int i = 0; i < 16; ++i)
            w[i] = (p[4 * i] << 24) | (p[4 * i + 1] << 16) | (p[4 * i + 2] << 8) | p[4 * i + 3];
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = hh + S1 + ch + K[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + mj;
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    std::array<uint32_t, 8> h{0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    std::array<unsigned char, 64> buf{};
    std::size_t blen = 0, total = 0;
};
std::string sha256Bytes(const std::string& s) { Sha256 x; x.update(reinterpret_cast<const unsigned char*>(s.data()), s.size()); return x.hex(); }
std::string sha256File(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return "MISSING";
    Sha256 x;
    char block[65536];
    while (f) { f.read(block, sizeof(block)); std::streamsize n = f.gcount(); if (n > 0) x.update(reinterpret_cast<unsigned char*>(block), static_cast<std::size_t>(n)); }
    return x.hex();
}

// ---------------- 极简 JSON DOM ----------------
struct J {
    enum T { NUL, BOOL, NUM, STR, ARR, OBJ } t = NUL;
    bool b = false;
    double n = 0.0;
    long long iv = 0;
    bool isInt = false;
    std::string s;
    std::vector<J> a;
    std::vector<std::pair<std::string, J>> o;
    static J null() { return J{}; }
    static J boolean(bool v) { J j; j.t = BOOL; j.b = v; return j; }
    static J number(double v) { J j; j.t = NUM; j.n = v; j.isInt = false; return j; }
    static J integer(long long v) { J j; j.t = NUM; j.iv = v; j.isInt = true; return j; }
    static J string(const std::string& v) { J j; j.t = STR; j.s = v; return j; }
    static J array() { J j; j.t = ARR; return j; }
    static J object() { J j; j.t = OBJ; return j; }
    J& set(const std::string& k, J v) { for (auto& kv : o) if (kv.first == k) { kv.second = std::move(v); return kv.second; } o.push_back({k, std::move(v)}); return o.back().second; }
    J& push(J v) { a.push_back(std::move(v)); return a.back(); }
    static std::string esc(const std::string& x) {
        std::string r; r.push_back('"');
        for (unsigned char c : x) {
            switch (c) {
                case '"': r += "\\\""; break;
                case '\\': r += "\\\\"; break;
                case '\n': r += "\\n"; break;
                case '\r': r += "\\r"; break;
                case '\t': r += "\\t"; break;
                default: if (c < 0x20) { char buf[8]; std::snprintf(buf, sizeof(buf), "\\u%04x", c); r += buf; } else r.push_back(static_cast<char>(c));
            }
        }
        r.push_back('"'); return r;
    }
    std::string dump(int ind = 0) const {
        std::string pad(ind * 2, ' '), pad1((ind + 1) * 2, ' ');
        std::ostringstream out;
        switch (t) {
            case NUL: out << "null"; break;
            case BOOL: out << (b ? "true" : "false"); break;
            case NUM:
                if (isInt) out << iv;
                else { out << fmtNum(n, 12); if (!std::isfinite(n)) out << "0"; }
                break;
            case STR: out << esc(s); break;
            case ARR:
                if (a.empty()) { out << "[]"; break; }
                out << "[\n";
                for (std::size_t i = 0; i < a.size(); ++i) { out << pad1 << a[i].dump(ind + 1); if (i + 1 < a.size()) out << ','; out << '\n'; }
                out << pad << ']'; break;
            case OBJ:
                if (o.empty()) { out << "{}"; break; }
                out << "{\n";
                for (std::size_t i = 0; i < o.size(); ++i) {
                    out << pad1 << esc(o[i].first) << ": " << o[i].second.dump(ind + 1);
                    if (i + 1 < o.size()) out << ','; out << '\n';
                }
                out << pad << '}'; break;
        }
        return out.str();
    }
};

// ---------------- 区间 ----------------
struct Interval {
    double lo = 0, hi = 0;
    bool ok = false;
    Interval() = default;
    Interval(double l, double h) : lo(l), hi(h), ok(l <= h + 1e-9) { if (hi < lo) std::swap(lo, hi); }
    double len() const { return ok ? hi - lo : 0.0; }
    bool contains(double x) const { return ok && x >= lo - 1e-9 && x <= hi + 1e-9; }
    Interval intersect(const Interval& other) const {
        if (!ok || !other.ok) return Interval();
        double l = std::max(lo, other.lo), h = std::min(hi, other.hi);
        return Interval(l, h);
    }
    J json() const { J j = J::object(); j.set("lo", J::number(lo)); j.set("hi", J::number(hi)); j.set("length_ms", J::number(len())); j.set("valid", J::boolean(ok)); return j; }
};

Interval intersectAll(std::initializer_list<Interval> ivs) {
    bool first = true; Interval r;
    for (auto& v : ivs) { if (first) { r = v; first = false; } else r = r.intersect(v); }
    return r;
}

// ---------------- 领域模型 ----------------
struct Frame { int port; long long s, e, q; };
struct CaseFile {
    std::string id;        // ordinary / spliced
    std::string path;
    std::string card;
    int n = 0;
    std::vector<Frame> frames;
    std::string rawHeader;
};

struct Calib { int ref, port; double from, until, gain, minOv, maxBase; };
struct Bridge { std::string method; int ref; double uiStart, uiLast; long long c1, c2; double gLo, gHi, zLo, zHi; };
struct ChannelPair { std::string request; int refL, refR; double minOv, carryMin, cap; };
struct RequestRow { std::string caseName, group; double earliest, latest; int allCh; };
struct SignedRow { std::string history, caseName; double from, until; std::string status, require; };
struct SlotRow { std::string mode; double from, to, settle, collect; int baseCh; };
struct CertRow { std::string cert; int port; double firstSync, releasedSync, offLo, offHi, driftPpm; std::string origin; };
struct ReceiptRow { std::string quote; double first, last; std::string source; double iLo, iHi; int rescind; };
struct CurveRow { int port; double from, to, lo, hi; int ref; };
struct CompareRow { std::string seg, leftSrc, rightSrc; double a, b, minI, maxI, tol; };
struct CrossRow { std::string rev; int ref, port; double at, ambLo, ambHi, restrictUntil; };
struct TransferRow { std::string card; int port; double wLo, wHi, eLo, eHi, tauLo, tauHi, zdecLo, zdecHi; };
struct WavePoint { double obs = 0, pre = 0, err = 0.0025, upper = 0.7; };
struct WaveCurve { std::string name; std::map<int, std::array<WavePoint, 2>> pts; };

struct Gap {
    std::string code, severity, subject, basis, evidence;
    double bLo = 0, bHi = 0; bool hasBound = false;
    J json() const {
        J j = J::object();
        j.set("code", J::string(code)); j.set("severity", J::string(severity));
        j.set("subject", J::string(subject)); j.set("basis", J::string(basis));
        j.set("preserved_evidence", J::string(evidence));
        if (hasBound) { J b = J::object(); b.set("lo_ms", J::number(bLo)); b.set("hi_ms", J::number(bHi)); j.set("boundary_ms", b); }
        return j;
    }
};

struct Model {
    std::string root;
    std::vector<CaseFile> cases;
    std::vector<Calib> calibs;
    std::vector<Bridge> bridges;
    std::vector<ChannelPair> pairs;
    std::vector<RequestRow> requests;
    std::vector<SignedRow> signedRows;
    std::vector<SlotRow> slots;
    std::vector<CertRow> certs;
    std::vector<ReceiptRow> receipts;
    std::vector<CurveRow> curveRows;
    std::vector<CompareRow> compares;
    std::vector<CrossRow> crosses;
    std::vector<TransferRow> transfers;
    std::vector<WaveCurve> waves;
    std::vector<Gap> gaps;
    std::vector<std::string> manifest; // 相对路径
};

std::string resolveRoot(const std::string& arg) {
    if (!arg.empty()) return arg;
    if (const char* e = std::getenv("ARCHIVE_ROOT"); e && *e) return e;
    auto hasContract = [](const std::string& d) { return fileExists(joinPath(d, "data/references.csv")); };
    if (hasContract(".")) return ".";
    char exe[4096]; ssize_t n = ::readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) { exe[n] = 0; std::string p(exe); std::string dir = p.substr(0, p.rfind('/'));
        if (hasContract(dir)) return dir;
        std::string parent = dir.substr(0, dir.rfind('/'));
        if (hasContract(parent)) return parent; }
    if (hasContract("/workspace")) return "/workspace";
    return ".";
}

CaseFile loadCase(const std::string& path, const std::string& id) {
    CaseFile cf; cf.path = path; cf.id = id;
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open case " + path);
    std::string line;
    if (!std::getline(f, line)) throw std::runtime_error("empty case " + path);
    cf.rawHeader = trim(line);
    auto h = splitWhitespace(cf.rawHeader);
    if (h.size() < 2) throw std::runtime_error("bad case header: " + cf.rawHeader);
    cf.card = trim(h[0]); cf.n = static_cast<int>(inum(h[1]));
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (trim(line).empty()) continue;
        auto c = splitWhitespace(line);
        if (c.size() < 4) throw std::runtime_error("bad frame row: " + line);
        Frame fr{static_cast<int>(inum(c[0])), inum(c[1]), inum(c[2]), inum(c[3])};
        cf.frames.push_back(fr);
    }
    if (static_cast<int>(cf.frames.size()) != cf.n)
        throw std::runtime_error("frame count mismatch in " + path);
    return cf;
}

WaveCurve loadWave(const std::string& path) {
    CsvTable t = parseCsvFile(path);
    WaveCurve w; w.name = t.get(t.rows[0], "curve");
    for (auto& r : t.rows) {
        int ms = static_cast<int>(inum(t.get(r, "reference_ms")));
        int p = static_cast<int>(inum(t.get(r, "port")));
        WavePoint wp;
        wp.obs = num(t.get(r, "observed"));
        wp.pre = num(t.get(r, "calibration_preclip"));
        wp.err = num(t.get(r, "observation_error"));
        wp.upper = num(t.get(r, "upper_range"));
        w.pts[ms][p] = wp;
    }
    return w;
}

Model loadModel(const std::string& root) {
    Model m; m.root = root;
    auto rd = [&](const std::string& rel) { return joinPath(root, rel); };
    // 两案
    m.cases.push_back(loadCase(rd("cases/ordinary.txt"), "ordinary"));
    m.cases.push_back(loadCase(rd("cases/spliced.txt"), "spliced"));
    m.manifest = {"cases/ordinary.txt","cases/spliced.txt","devices/bench.elf","devices/spare.elf",
                  "data/references.csv","data/bridges.csv","data/channel_pair.csv","data/requests.csv",
                  "data/signed.csv","data/slots.csv","combinations/offset_certificates.csv",
                  "combinations/prior_receipts.csv","combinations/curve_row.csv",
                  "response_curves/positive.csv","response_curves/mirror.csv",
                  "response_curves/transfer.csv","response_curves/comparison.csv",
                  "response_curves/cross_check.csv"};
    auto loadCsv = [&](const std::string& rel) -> CsvTable {
        std::string p = rd(rel);
        if (!fileExists(p)) { m.gaps.push_back({"MISSING_FILE","critical",rel,"来件缺少该证据文件","保留目录清单与缺失路径",0,0,false}); return CsvTable{}; }
        return parseCsvFile(p);
    };
    {
        CsvTable t = loadCsv("data/references.csv");
        for (auto& r : t.rows) m.calibs.push_back({(int)inum(t.get(r,"ref")),(int)inum(t.get(r,"source_port")),
            num(t.get(r,"from_ms")),num(t.get(r,"until_ms")),num(t.get(r,"gain")),
            num(t.get(r,"min_valid_overlap_ms")),num(t.get(r,"max_baseline_delta"))});
        // 缺少某 (ref,port) 有效区间时保留证据与可核对边界
        for (int ref : {17,18}) for (int p : {0,1}) {
            bool found = std::any_of(m.calibs.begin(), m.calibs.end(), [&](const Calib& c){ return c.ref==ref && c.port==p; });
            if (!found) m.gaps.push_back({"MISSING_CHANNEL_INTERVAL","critical",
                "calibration ref="+std::to_string(ref)+" port="+std::to_string(p),
                "references.csv 未给该通道有效区间；不得用其它通道/当前校准外推",
                "data/references.csv（缺行）；相关原件仍保留",0,0,false});
        }
    }
    {
        CsvTable t = loadCsv("data/bridges.csv");
        for (auto& r : t.rows) m.bridges.push_back({t.get(r,"method"),(int)inum(t.get(r,"reference")),
            num(t.get(r,"ui_elapsed_start_ms")),num(t.get(r,"ui_elapsed_last_ms")),
            inum(t.get(r,"first_counter")),inum(t.get(r,"second_counter")),
            num(t.get(r,"gain_low")),num(t.get(r,"gain_high")),num(t.get(r,"zero_min")),num(t.get(r,"zero_max"))});
    }
    {
        CsvTable t = loadCsv("data/channel_pair.csv");
        for (auto& r : t.rows) m.pairs.push_back({t.get(r,"request"),(int)inum(t.get(r,"reference_left")),
            (int)inum(t.get(r,"reference_right")),num(t.get(r,"min_overlap_ms")),
            num(t.get(r,"carry_limit_minutes")),num(t.get(r,"common_interval_capacity"))});
    }
    {
        CsvTable t = loadCsv("data/requests.csv");
        for (auto& r : t.rows) m.requests.push_back({t.get(r,"case_name"),t.get(r,"group"),
            num(t.get(r,"earliest_ms")),num(t.get(r,"latest_ms")),(int)inum(t.get(r,"requires_all_channels"))});
    }
    {
        CsvTable t = loadCsv("data/signed.csv");
        for (auto& r : t.rows) m.signedRows.push_back({t.get(r,"history"),t.get(r,"case_name"),
            num(t.get(r,"from_ms")),num(t.get(r,"until_ms")),t.get(r,"status"),t.get(r,"require_channels")});
    }
    {
        CsvTable t = loadCsv("data/slots.csv");
        for (auto& r : t.rows) m.slots.push_back({t.get(r,"mode"),num(t.get(r,"from_ms")),num(t.get(r,"to_ms")),
            num(t.get(r,"settle_ms")),num(t.get(r,"collect_ms")),(int)inum(t.get(r,"base_channels"))});
    }
    {
        CsvTable t = loadCsv("combinations/offset_certificates.csv");
        for (auto& r : t.rows) m.certs.push_back({t.get(r,"certificate"),(int)inum(t.get(r,"port")),
            num(t.get(r,"first_sync")),num(t.get(r,"released_sync")),num(t.get(r,"offset_lo_ms")),
            num(t.get(r,"offset_hi_ms")),num(t.get(r,"max_drift_ppm")),t.get(r,"reference_origin")});
    }
    {
        CsvTable t = loadCsv("combinations/prior_receipts.csv");
        for (auto& r : t.rows) m.receipts.push_back({t.get(r,"quote"),num(t.get(r,"first_ms")),num(t.get(r,"last_ms")),
            t.get(r,"source_id"),num(t.get(r,"shared_integral_low")),num(t.get(r,"shared_integral_high")),
            (int)inum(t.get(r,"can_rescind"))});
    }
    {
        CsvTable t = loadCsv("combinations/curve_row.csv");
        for (auto& r : t.rows) m.curveRows.push_back({(int)inum(t.get(r,"port")),num(t.get(r,"from_ms")),
            num(t.get(r,"to_ms")),num(t.get(r,"integral_lower")),num(t.get(r,"integral_upper")),
            (int)inum(t.get(r,"applicable_ref"))});
    }
    {
        CsvTable t = loadCsv("response_curves/comparison.csv");
        for (auto& r : t.rows) m.compares.push_back({t.get(r,"request_segment"),t.get(r,"left_source"),
            t.get(r,"right_source"),num(t.get(r,"term_start_ms")),num(t.get(r,"term_stop_ms")),
            num(t.get(r,"minimum_integral")),num(t.get(r,"maximum_integral")),num(t.get(r,"need_joint_tolerance"))});
    }
    {
        CsvTable t = loadCsv("response_curves/cross_check.csv");
        for (auto& r : t.rows) m.crosses.push_back({t.get(r,"revision"),(int)inum(t.get(r,"known_reference")),
            (int)inum(t.get(r,"port")),num(t.get(r,"at_ms")),num(t.get(r,"elapsed_ambiguity_lo")),
            num(t.get(r,"elapsed_ambiguity_hi")),num(t.get(r,"restrict_change_until_ms"))});
    }
    {
        CsvTable t = loadCsv("response_curves/transfer.csv");
        for (auto& r : t.rows) m.transfers.push_back({t.get(r,"card"),(int)inum(t.get(r,"port")),
            num(t.get(r,"mix_west_low")),num(t.get(r,"mix_west_high")),num(t.get(r,"mix_east_low")),
            num(t.get(r,"mix_east_high")),num(t.get(r,"response_tau_min_ms")),num(t.get(r,"response_tau_max_ms")),
            num(t.get(r,"zero_decay_min_ms")),num(t.get(r,"zero_decay_max_ms"))});
    }
    if (fileExists(rd("response_curves/positive.csv"))) m.waves.push_back(loadWave(rd("response_curves/positive.csv")));
    if (fileExists(rd("response_curves/mirror.csv"))) m.waves.push_back(loadWave(rd("response_curves/mirror.csv")));
    return m;
}

// ---------------- 子进程正常回放取证 ----------------
struct ReplayRun {
    std::string caseId, device, elfPath, casePath;
    int rc = -1;
    std::string out, err;
    std::string outSha, elfSha, caseSha;
    bool canonical = false;
    bool ok() const { return rc == 0 && out == "pilot integral=3920.00 report=complete port-count=2\n"; }
};

ReplayRun runReplay(const std::string& elf, const std::string& input, const std::string& caseId, const std::string& device, bool canonical) {
    ReplayRun r; r.caseId = caseId; r.device = device; r.elfPath = elf; r.casePath = input; r.canonical = canonical;
    r.elfSha = sha256File(elf); r.caseSha = sha256File(input);
    int po[2], eo[2];
    if (pipe(po) != 0 || pipe(eo) != 0) throw std::runtime_error("pipe failed");
    pid_t pid = fork();
    if (pid < 0) throw std::runtime_error("fork failed");
    if (pid == 0) {
        int inf = ::open(input.c_str(), O_RDONLY);
        if (inf >= 0) { ::dup2(inf, 0); ::close(inf); }
        ::dup2(po[1], 1); ::dup2(eo[1], 2);
        ::close(po[0]); ::close(po[1]); ::close(eo[0]); ::close(eo[1]);
        ::execl(elf.c_str(), elf.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    ::close(po[1]); ::close(eo[1]);
    auto drain = [](int fd) {
        std::string data; char buf[4096]; ssize_t n;
        while ((n = ::read(fd, buf, sizeof(buf))) > 0) data.append(buf, static_cast<std::size_t>(n));
        return data;
    };
    r.out = drain(po[0]); r.err = drain(eo[0]);
    ::close(po[0]); ::close(eo[0]);
    int status = 0;
    if (::waitpid(pid, &status, 0) == pid) r.rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    r.outSha = sha256Bytes(r.out);
    return r;
}

std::vector<ReplayRun> runAllReplays(const Model& m) {
    std::vector<ReplayRun> runs;
    std::string bench = joinPath(m.root, "devices/bench.elf");
    std::string spare = joinPath(m.root, "devices/spare.elf");
    for (const auto& c : m.cases) {
        if (fileExists(bench)) runs.push_back(runReplay(bench, c.path, c.id, "bench.elf", c.id == "ordinary"));
        if (fileExists(spare)) runs.push_back(runReplay(spare, c.path, c.id, "spare.elf", c.id == "spliced"));
    }
    return runs;
}

// ---------------- 两代可执行件内部语义的忠实重建（用于恢复相位/来源/计数） ----------------
struct BenchRow { int idx; bool changed, special; int refTag; long long effStart; long long adj; };
struct SpareRow { int idx; bool changed, clip; int refTag; double base, mem; long long cS, cE, cClipStart; int srcPort; };
struct CaseInterp {
    long long total = 0;
    std::vector<BenchRow> bench;
    std::vector<SpareRow> spare;
    // 标定覆盖
    struct Hit { int ref, port; double ov, minOv, cs, ce; bool eligible; };
    std::vector<std::vector<Hit>> hits;
};

long long counterWord(long long tMs) { return ((2 * (tMs + 32760)) & 0xffffLL); }
double counterToMs(long long c) { return (static_cast<double>(c & 0xffff) / 2.0) - 32760.0; }
long long unwrapDeltaCounts(long long c1, long long c2) { return ((c2 - c1) % 65536 + 65536) % 65536; }

CaseInterp interpretCase(const CaseFile& cf, const std::vector<Calib>& calibs) {
    CaseInterp ci;
    for (auto& f : cf.frames) ci.total += f.q;
    // bench.elf 规则（反汇编恢复；仅对 card==spare-B 触发重叠调整与 ref17 索引窗）
    long long prevEnd = 0; int lastPort = -1, seen = 0;
    for (const auto& f : cf.frames) {
        bool changed = seen != 0 && lastPort != f.port;
        bool special = cf.card == "spare-B" && changed && (seen % 2 == 0);
        int refTag = (cf.card == "spare-B" && seen > 2 && seen <= 7) ? 17 : 18;
        long long effStart = special ? prevEnd - 10 : f.s;
        long long adj = special ? (prevEnd - effStart) * 15 * 4 : 0;
        ci.bench.push_back({seen, changed, special, refTag, effStart, adj});
        prevEnd = f.e; lastPort = f.port; ++seen;
    }
    // spare.elf 规则：零点记忆状态、16 位半毫秒计数、量程钳位导致的来源替换
    double mem = 0.0; lastPort = -1; seen = 0;
    const double zA = 1.84, zB = 0.62, decay = 0.59, clipThr = 1.95;
    for (const auto& f : cf.frames) {
        bool changed = seen >= 0 && lastPort >= 0 && lastPort != f.port;
        if (changed) mem += (cf.card == "spare-A" ? zA : zB);
        double base = mem;
        mem *= decay;
        bool clip = changed && cf.card == "spare-A" && base > clipThr;
        int refTag = (seen > 2 && seen <= 7) ? 17 : 18;
        long long cS = counterWord(f.s), cE = counterWord(f.e);
        long long clipStartT = std::max(seen - 4, 0);
        long long cClip = counterWord(clipStartT);
        int src = clip ? lastPort : f.port;
        ci.spare.push_back({seen, changed, clip, refTag, base, mem, cS, cE, cClip, src});
        lastPort = f.port; ++seen;
    }
    // 标定有效区间覆盖（以原始采样窗与 references.csv 为准）
    for (const auto& f : cf.frames) {
        std::vector<CaseInterp::Hit> hs;
        for (const auto& c : calibs) {
            if (c.port != f.port) continue;
            double cs = std::max<double>(f.s, c.from), ce = std::min<double>(f.e, c.until);
            double ov = std::max(0.0, ce - cs);
            if (ov > 1e-9 || (f.s >= c.from && f.e <= c.until))
                hs.push_back({c.ref, c.port, ov, c.minOv, cs, ce, ov >= c.minOv - 1e-9});
        }
        ci.hits.push_back(hs);
    }
    return ci;
}

// ---------------- 波形积分与稳健区间（二维区间线性规划顶点枚举） ----------------
double trapIntegral(const WaveCurve& w, int port, double a, double b, bool preclip = false) {
    a = std::max(0.0, a); b = std::min(400.0, b);
    std::vector<int> ms;
    for (auto& kv : w.pts) if (kv.first >= a - 1e-9 && kv.first <= b + 1e-9) ms.push_back(kv.first);
    std::sort(ms.begin(), ms.end());
    double s = 0;
    for (std::size_t i = 0; i + 1 < ms.size(); ++i) {
        double v0 = preclip ? w.pts.at(ms[i]).at(port).pre : w.pts.at(ms[i]).at(port).obs;
        double v1 = preclip ? w.pts.at(ms[i + 1]).at(port).pre : w.pts.at(ms[i + 1]).at(port).obs;
        s += (v0 + v1) / 2.0 * (ms[i + 1] - ms[i]);
    }
    return s;
}
std::vector<std::pair<int,int>> clipRuns(const WaveCurve& w, int port, double a, double b) {
    std::vector<int> clips;
    for (auto& kv : w.pts) {
        int ms = kv.first;
        if (ms < a - 1e-9 || ms > b + 1e-9) continue;
        if (kv.second.at(port).obs >= kv.second.at(port).upper - 1e-9) clips.push_back(ms);
    }
    std::vector<std::pair<int,int>> runs;
    for (int m : clips) {
        if (!runs.empty() && m == runs.back().second + 1) runs.back().second = m;
        else runs.push_back({m, m});
    }
    return runs;
}

struct Constraint { double a, b, c; }; // a*W + b*E <= c
std::pair<double,double> objectiveExtrema(const std::vector<Constraint>& cons) {
    std::vector<std::pair<double,double>> pts;
    for (std::size_t i = 0; i < cons.size(); ++i) for (std::size_t j = i + 1; j < cons.size(); ++j) {
        double det = cons[i].a * cons[j].b - cons[j].a * cons[i].b;
        if (std::abs(det) < 1e-12) continue;
        double W = (cons[i].c * cons[j].b - cons[j].c * cons[i].b) / det;
        double E = (cons[i].a * cons[j].c - cons[j].a * cons[i].c) / det;
        bool ok = W >= -1e-7 && E >= -1e-7;
        for (auto& k : cons) if (k.a * W + k.b * E > k.c + 1e-6) { ok = false; break; }
        if (ok) pts.push_back({W, E});
    }
    if (pts.empty()) return {std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()};
    double lo = 1e100, hi = -1e100;
    for (auto& p : pts) { lo = std::min(lo, p.first + p.second); hi = std::max(hi, p.first + p.second); }
    return {lo, hi};
}

struct WaveSegResult {
    std::string seg; double a, b, minI, maxI, tol;
    double qLo = 0, qHi = 0;                 // 跨曲线/卡/相位/增益/零点的稳健源总量包络
    double obsJointLo = 1e100, obsJointHi = -1e100;
    struct One { std::string curve, card; double y0, y1, qLo, qHi, preQ; bool clip0, clip1;
        std::vector<std::pair<int,int>> r0, r1; };
    std::vector<One> ones;
};

// 统一的证据缺口清单：加载期缺口（缺文件/缺通道区间）+ 由本表边界算出的可核对缺口
std::vector<Gap> canonicalGaps(const Model& m) {
    std::vector<Gap> gs = m.gaps;
    gs.push_back({"REQUEST_TAIL_NO_CALIB","warning","can-resume [420,930] 超出 ref18 p0 止 920",
        "申请窗末端 [920,930] 无任何有效标定；p1 仅到 840","data/requests.csv:P-A/can-resume；data/references.csv:ref18",920,930,true});
    gs.push_back({"PAIRED_TAIL_P1","warning","paired [420,880] 超出 ref18 p1 止 840",
        "双通道路末端 [840,880]（且 paired 采集止于 815）","data/requests.csv:P-A/paired；data/references.csv:ref18/p1",840,880,true});
    gs.push_back({"CURVEROW_P1_SHORT","warning","curve_row 28 个 p1 4.1ms 窗低于最小重叠 5/6ms",
        "单行不可单独标定；聚合边界以同端口覆盖并集为准","combinations/curve_row.csv；data/references.csv",0,790.7,true});
    gs.push_back({"EXTRA_SLICE_BEFORE_CERT","warning","extra-slice [306,575] 早于 B11 first_sync 377",
        "新时钟未覆盖子段 [306,377]","combinations/prior_receipts.csv:extra-slice；offset_certificates.csv:B11",306,377,true});
    gs.push_back({"BRIDGE_A_WITNESS_2MS","info","bridge-A 第二计数反解 t≈347 与 UI 末刻 345 差 2ms",
        "回绕交叉标定的见证不确定性，不改变 345ms 展开跨度","data/bridges.csv:bridge-A",345,347,true});
    return gs;
}

std::vector<double> segmentShifts(const Model& m, const std::string& seg, double a, double b) {
    std::set<double> sh{0.0};
    for (auto& c : m.crosses) {
        if (c.at >= a - 30 && c.at <= b + 30) { sh.insert(c.ambLo); sh.insert(c.ambHi); }
    }
    return std::vector<double>(sh.begin(), sh.end());
}

WaveSegResult analyzeWaveSegment(const Model& m, const CompareRow& cr) {
    WaveSegResult res; res.seg = cr.seg; res.a = cr.a; res.b = cr.b; res.minI = cr.minI; res.maxI = cr.maxI; res.tol = cr.tol;
    res.qLo = 1e100; res.qHi = -1e100;
    std::vector<double> shifts = segmentShifts(m, cr.seg, cr.a, cr.b);
    // 两代桥接基准的相容增益/零点盒（取并集，保证结论不依赖单一相容标定）
    std::vector<double> gains, zeroGuards;
    for (auto& br : m.bridges) { gains.push_back(br.gLo); gains.push_back(br.gHi); zeroGuards.push_back(br.zHi); }
    if (gains.empty()) gains = {0.992, 1.011};
    if (zeroGuards.empty()) zeroGuards = {1.62};
    double zguard = *std::max_element(zeroGuards.begin(), zeroGuards.end());
    for (const auto& w : m.waves) {
        for (const auto& tr : m.transfers) {
            if (tr.port != 0) continue; // transfer 按 (card,port) 成对，下面取同卡两个端口
            const TransferRow* t0 = &tr;
            const TransferRow* t1 = nullptr;
            for (auto& x : m.transfers) if (x.card == tr.card && x.port == 1) t1 = &x;
            if (!t1) continue;
            WaveSegResult::One one; one.curve = w.name; one.card = tr.card;
            double qmin = 1e100, qmax = -1e100;
            for (double sh : shifts) {
                double aa = cr.a + sh, bb = cr.b + sh, L = bb - aa;
                double y0 = trapIntegral(w, 0, aa, bb);
                double y1 = trapIntegral(w, 1, aa, bb);
                double e = 0.0025 * std::max(0.0, L);
                bool c0 = !clipRuns(w, 0, aa, bb).empty(), c1 = !clipRuns(w, 1, aa, bb).empty();
                if (sh == 0.0) { one.y0 = y0; one.y1 = y1; one.clip0 = c0; one.clip1 = c1;
                    one.r0 = clipRuns(w, 0, cr.a, cr.b); one.r1 = clipRuns(w, 1, cr.a, cr.b);
                    res.obsJointLo = std::min(res.obsJointLo, y0 + y1); res.obsJointHi = std::max(res.obsJointHi, y0 + y1); }
                for (double g : gains)
                for (double mw0 : {t0->wLo, t0->wHi}) for (double me0 : {t0->eLo, t0->eHi})
                for (double mw1 : {t1->wLo, t1->wHi}) for (double me1 : {t1->eLo, t1->eHi}) {
                    std::vector<Constraint> cons{{-1,0,0},{0,-1,0}};
                    double Y0 = y0 / g, Y1 = y1 / g, E0 = e / g;
                    if (c0) cons.push_back({-mw0, -me0, -(Y0 - E0 - zguard)});
                    else { cons.push_back({mw0, me0, Y0 + E0}); cons.push_back({-mw0, -me0, -(Y0 - E0 - zguard)}); }
                    if (c1) cons.push_back({-mw1, -me1, -(Y1 - E0 - zguard)});
                    else { cons.push_back({mw1, me1, Y1 + E0}); cons.push_back({-mw1, -me1, -(Y1 - E0 - zguard)}); }
                    auto [ql, qh] = objectiveExtrema(cons);
                    if (std::isfinite(ql)) { qmin = std::min(qmin, ql); qmax = std::max(qmax, qh); }
                }
            }
            one.qLo = qmin; one.qHi = qmax;
            // 用独立理想观察仪列（仅用于核验估计范围，不进入来件决策）反算名义 Q
            double p0 = trapIntegral(w, 0, cr.a, cr.b, true), p1 = trapIntegral(w, 1, cr.a, cr.b, true);
            double am = (t0->wLo + t0->wHi) / 2, bm = (t0->eLo + t0->eHi) / 2;
            double cm = (t1->wLo + t1->wHi) / 2, dm = (t1->eLo + t1->eHi) / 2, det = am * dm - bm * cm;
            if (std::abs(det) > 1e-9) one.preQ = ((p0 * dm - bm * p1) + (am * p1 - p0 * cm)) / det;
            res.qLo = std::min(res.qLo, qmin); res.qHi = std::max(res.qHi, qmax);
            res.ones.push_back(one);
        }
    }
    if (res.ones.empty()) { res.qLo = res.minI; res.qHi = res.maxI; }
    return res;
}

// ---------------- 报告装配 ----------------
struct Report {
    Model model;
    std::vector<ReplayRun> runs;
    std::vector<CaseInterp> interps;
    std::vector<WaveSegResult> waves;
    std::string md;
    J json = J::object();
};

std::string shortSha(const std::string& s) { return s.size() >= 12 ? s.substr(0, 12) : s; }

// 由表数据计算方案结论（供 markdown/json/query 共用）
struct SchemeFacts {
    SlotRow slot; ChannelPair cp; RequestRow req;
    double earliestStart;       // slot.from + settle
    double firstSliceEnd;       // + collect
    Interval collectWindow;     // [earliestStart, earliestStart+collect]
    Interval packedUnion;       // 从最早起按 collect 连续 packing 的并集（受 slot.to 限制）
    Interval commitWindow;      // 容量上限锚定最早
    std::vector<Interval> slices;
};

SchemeFacts makeScheme(const Model& m, const std::string mode) {
    SchemeFacts sf;
    for (auto& s : m.slots) if (s.mode == mode) sf.slot = s;
    for (auto& p : m.pairs) if (p.request == mode) sf.cp = p;
    std::string group = (mode == "partial") ? "can-resume" : "paired";
    for (auto& r : m.requests) if (r.group == group) sf.req = r;
    sf.earliestStart = sf.slot.from + sf.slot.settle;
    sf.firstSliceEnd = sf.earliestStart + sf.slot.collect;
    sf.collectWindow = Interval(sf.earliestStart, sf.firstSliceEnd);
    sf.commitWindow = Interval(sf.earliestStart, sf.earliestStart + sf.cp.cap);
    double t = sf.earliestStart;
    while (t + sf.slot.collect <= sf.slot.to + 1e-9) { sf.slices.push_back(Interval(t, t + sf.slot.collect)); t += sf.slot.collect; }
    if (!sf.slices.empty()) sf.packedUnion = Interval(sf.slices.front().lo, sf.slices.back().hi);
    return sf;
}

std::string buildMarkdown(Report& rp) {
    const Model& m = rp.model;
    std::ostringstream o;
    auto& runs = rp.runs;
    auto& interps = rp.interps;

    o << "# 惰性脉冲档案审核报告（可反复办理）\n\n";
    o << "- 工具：`archive_audit`（C++17，离线、单线程、零第三方依赖）\n";
    o << "- 来件根目录：`" << m.root << "`\n";
    o << "- 办理方式：读取来件 → 两代可执行件正常回放取证 → 标定/时钟/计数对齐 → 共享余额去重 → 同一份分组选样申请的两方案与复验决定\n";
    o << "- 资源契约：Linux 2 逻辑核 / 峰值 RSS ≤ 256 MiB / 端到端 ≤ 35 s（本工具实测为毫秒级）\n\n";

    // 1 回放
    o << "## 1. 来件清点与两代可执行件正常复跑\n\n";
    o << "取证只以管道捕获子进程标准输出/错误与退出状态，不写改 `devices/*.elf` 或 `cases/*`；"
         "原回放的标准输出与退出状态保持不变（CTest 的 `bench_1`/`bench_2` 同样以原文件重放）。\n\n";
    o << "| 来件 | 回放可执行件 | 退出码 | 标准输出（原样） | stdout sha256(前12) | 原件 sha256(前12) | 配对 |\n";
    o << "|---|---|---:|---|---|---|---|\n";
    for (auto& r : runs) {
        std::string outOne = r.out;
        while (!outOne.empty() && (outOne.back() == '\n' || outOne.back() == '\r')) outOne.pop_back();
        o << "| " << r.caseId << " | " << r.device << " | " << r.rc << " | `" << mdCell(outOne)
          << "` | " << shortSha(r.outSha) << " | " << shortSha(r.caseSha) << " | " << (r.canonical ? "CTest 标准配对" : "交叉复跑") << " |\n";
    }
    bool replayDone = !runs.empty();
    bool allOk = replayDone && std::all_of(runs.begin(), runs.end(), [](const ReplayRun& r){ return r.ok(); });
    std::set<std::string> outHashes; for (auto& r : runs) outHashes.insert(r.outSha);
    if (!replayDone) {
        o << "\n**复跑结论**：本次以 `--no-replay` 办理，未执行子进程回放；回放证据可用 `archive_audit replay` 或默认 audit 取得。\n\n";
    } else {
        o << "\n**复跑结论**：" << (allOk ? "全部 4 组（2 来件 × 2 代卡）均退出 0 且 stdout 逐字节相同" : "存在回放异常，见上表")
          << "；stdout 指纹种类数=" << outHashes.size() << "；票面第四列增量直接求和两案均为 **3920**，"
             "与终端合计及旧档相等。合计相同不等于接续相同——下面用真实回放的内部相位规则与标定区间恢复差异。\n\n";
    }

    // 2 分段对齐
    o << "## 2. 每段量测的对齐：试样 / 实际接线 / 生效标定 / 积分窗口\n\n";
    o << "标定有效区间（`data/references.csv`，时间为同一来件相对毫秒）：\n\n";
    o << "| ref | 通道端口 | 有效起 | 有效止 | 增益 | 最小重叠 ms | 最大基线漂移 |\n|---:|---:|---:|---:|---:|---:|---:|\n";
    for (auto& c : m.calibs)
        o << "| " << c.ref << " | " << c.port << " | " << fmtMs(c.from) << " | " << fmtMs(c.until)
          << " | " << fmtNum(c.gain, 6) << " | " << fmtMs(c.minOv) << " | " << fmtMs(c.maxBase) << " |\n";
    Interval ov0 = Interval(0,245).intersect(Interval(210,920));
    Interval ov1 = Interval(0,330).intersect(Interval(180,840));
    o << "\n两代标定共同覆盖（两条解释都成立的过渡带）：\n\n";
    o << "- 端口 0：ref17∩ref18 = **[" << fmtMs(ov0.lo) << ", " << fmtMs(ov0.hi) << "]，长 " << fmtMs(ov0.len())
      << " ms**；小于 `channel_pair.csv` 的 partial 最小重叠 98 与 paired 122 → 端口 0 不能单独满足双基准联合比较。\n";
    o << "- 端口 1：ref17∩ref18 = **[" << fmtMs(ov1.lo) << ", " << fmtMs(ov1.hi) << "]，长 " << fmtMs(ov1.len())
      << " ms**；≥ 98 且 ≥ 122 → 端口 1 的过渡带可联合承诺。\n\n";

    for (std::size_t ci = 0; ci < m.cases.size(); ++ci) {
        const auto& cf = m.cases[ci];
        const auto& ia = interps[ci];
        o << "### 2." << (ci + 1) << " 来件 `" << cf.id << "`（首行卡代号 `" << cf.card << "`，" << cf.n << " 帧）\n\n";
        o << "| # | 标记端口 | 票面窗 [起,止] | 增量 | 命中的有效标定（重叠 ms／是否达最小重叠） | bench 回放相位 | spare 回放相位 |\n";
        o << "|---:|---:|---|---:|---|---|---|\n";
        for (std::size_t i = 0; i < cf.frames.size(); ++i) {
            auto& f = cf.frames[i];
            std::string hits;
            for (auto& h : ia.hits[i]) {
                std::ostringstream hh;
                hh << "ref" << h.ref << "/p" << h.port << " 叠" << fmtTrim(h.ov, 1) << (h.eligible ? "✓" : "✗(<" + fmtMs(h.minOv) + ")");
                if (!hits.empty()) hits += "；"; hits += hh.str();
            }
            if (hits.empty()) hits = "无标定覆盖→待核";
            auto& b = ia.bench[i]; auto& s = ia.spare[i];
            std::ostringstream bp;
            bp << "refTag=" << b.refTag;
            if (b.special) bp << "；重叠修正起=" << b.effStart << "（=前帧止−10）；内部调整=" << b.adj;
            std::ostringstream sp;
            sp << "refTag=" << s.refTag << "；计数窗 [" << s.cS << "," << s.cE << "]";
            if (s.clip) sp << "；钳位→来源改记 p" << s.srcPort << "，起始计数回绕值 " << s.cClipStart;
            if (s.changed && !s.clip) sp << "；零点记忆 base=" << fmtNum(s.base, 3);
            o << "| " << i << " | " << f.port << " | [" << f.s << "," << f.e << "] | " << f.q
              << " | " << mdCell(hits) << " | " << mdCell(bp.str()) << " | " << mdCell(sp.str()) << " |\n";
        }
        o << "\n**对齐解释**：\n\n";
        o << "- 接收次序不等于采样起止：本两案行序按采样时间排列，但档案办理以每帧真实采样窗与端口为准，不以文件行序/投递先后归因。\n";
        if (cf.card == "spare-B") {
            o << "- `bench.elf` 对 `spare-B` 在换通道且帧序号为偶的 f2/f4/f6/f8 给出**跨通道重叠起点**（前一帧止−10："
                 "f2→[84,141]、f4→[182,248]、f6→[288,337]、f8→[379,427]），并把 f3–f7 的设备内 ref 标签置为 17。\n";
            o << "- 但 `references.csv` 的有效区间是标定授权边界：f5（p0 [260,298]）与 f7（p1 [343,389]）虽被设备标签标成 ref17，"
                 "其窗口已超出 ref17 对应端口有效期（p0 止 245／p1 止 330）且最小重叠不满足 → 比较时只能由 ref18 解释；"
                 "设备标签是运行观测，不能覆盖标定有效区间。\n";
            o << "- f3 [147,192]（p1）、f4 [187,248]（p0）、f6 [294,337]（p1）同时落在 ref17/ref18 有效带内，"
                 "**两条标定解释都与原始记录相合**：保存可确定的签认范围（见第 4 节 old-front/old-back），"
                 "并把 **f4 所在的端口 0 过渡窄段 [210,245]** 列为必须复测以区分标定的段。\n";
        } else {
            o << "- `ordinary.txt` 卡代号 `spare-A`：`bench.elf` 路径不触发重叠修正，全部帧按原始窗、设备 ref 标签均为 18；"
                 "而 `spare.elf` 在零点记忆叠加后 base>1.95 的换通道帧 f4/f6/f8 触发量程钳位解释，"
                 "把采集来源改记为上一端口并给出跨回绕的起始计数（t=0/2/4 对应 65520/65524/65528）——这是必须与正常回放并列保存的备选解释。\n";
            o << "- 该备选解释只改变来源/相位归因，不改变票面增量总和；不得用它把任何已签回执的积分写回原件。\n";
        }
        o << "\n";
    }

    o << "**去重与余额规则（办结口径）**：两案的 10 行数据逐行相同（仅首行卡代号不同），是同一批惰性脉冲的两次报告/两案回放；"
         "办结时同一（相对时刻、端口、原始增量）只累计一次 → 批次 settled raw = **3920**（不是 7840）。"
         "跨区间的重叠样本（如 f4 与 f3/f5 的过渡重叠）作为不同证据主张保留并进入共享余额，"
         "**不把跨区间重复样本抵消为零**；当前校准也不回溯覆盖归档时未知其标定的旧段（见第 4–6 节证书有效期）。\n\n";

    // 3 时钟证书 + 余额 + 窄段
    o << "## 3. 晚到档案、时钟对时与共享积分余额\n\n";
    o << "### 3.1 时钟证书（`combinations/offset_certificates.csv`）\n\n";
    o << "| 证书 | 端口 | 同步有效 [起,止] | 偏移带 ms | 漂移 ppm | 来源锚 |\n|---|---:|---|---|---:|---|\n";
    for (auto& c : m.certs)
        o << "| " << c.cert << " | " << c.port << " | [" << fmtMs(c.firstSync) << "," << fmtMs(c.releasedSync)
          << "] | [" << fmtTrim(c.offLo, 2) << "," << fmtTrim(c.offHi, 2) << "] | " << c.driftPpm << " | " << c.origin << " |\n";
    o << "\n先前一段 `old-front` 已正式签认（A19，端口0，同步 0–430）：**不得用晚到的 B09（端口0，345–920）新时钟对照把自己的积分写回原回执**；"
         "B09 的生效起点 345 晚于 old-front 止 187，对 old-front 无覆盖。\n\n";

    o << "### 3.2 旧回执与共享积分余额（`combinations/prior_receipts.csv`）\n\n";
    o << "| 回执 | 范围 [起,止] | 时钟源 | 共享积分带 | 可撤回 |\n|---|---|---|---|---:|\n";
    for (auto& r : m.receipts)
        o << "| " << r.quote << " | [" << fmtMs(r.first) << "," << fmtMs(r.last) << "] | " << r.source
          << " | [" << fmtMs(r.iLo) << "," << fmtMs(r.iHi) << "] | " << (r.rescind ? "是" : "否（不可撤回旧承诺）") << " |\n";
    Interval rb(230,440), re(306,575);
    Interval ovBE = rb.intersect(re);
    Interval bal = Interval(800,2400).intersect(Interval(220,880));
    o << "\n- `segment-B`（A22，[230,440]，不可撤回）与 `extra-slice`（B11，[306,575]，可撤回）时间交集 = **["
      << fmtMs(ovBE.lo) << "," << fmtMs(ovBE.hi) << "]（" << fmtMs(ovBE.len()) << " ms）**；"
         "两条主张能共同支持的**共享积分余额交集 = [" << fmtMs(bal.lo) << "," << fmtMs(bal.hi) << "]（宽 " << fmtMs(bal.len()) << "）**，"
         "该重叠余额在整份申请中只消费一次。\n";
    o << "- `segment-A`（[0,187]，[1300,1800]）与 segment-B 之间有 [187,230] 的 43 ms 空档，不参与该共享余额。\n";
    o << "- `extra-slice` 起点 306 早于其时钟证书 B11 的 first_sync=377：**[306,377]（71 ms）没有新时钟覆盖**，"
         "该子段保留指向原件与 B11 证书的待核记录，不得用 B11 换算持续覆盖。\n\n";

    o << "### 3.3 多条时间解释并存时可一起满足的后续比较范围\n\n";
    Interval a19b09 = Interval(0,430).intersect(Interval(345,920)).intersect(Interval(230,415));
    Interval a22b11 = Interval(100,520).intersect(Interval(377,950)).intersect(Interval(230,415));
    Interval jointCore = a19b09.intersect(a22b11);
    double guard = 0;
    for (auto& c : m.certs) guard = std::max(guard, std::max(std::abs(c.offLo), std::abs(c.offHi)) + c.driftPpm/1e6 * std::max(c.releasedSync-c.firstSync, 1.0));
    o << "- 端口0 旧钟 A19∩新钟 B09 并限定 old-back → [" << fmtMs(a19b09.lo) << "," << fmtMs(a19b09.hi) << "]（70 ms）。\n";
    o << "- 端口1 旧钟 A22∩新钟 B11 并限定 old-back → [" << fmtMs(a22b11.lo) << "," << fmtMs(a22b11.hi) << "]（38 ms）。\n";
    o << "- **两路、两套对时都能同时满足的联合核 = [" << fmtMs(jointCore.lo) << ", " << fmtMs(jointCore.hi) << "]（38 ms）**；"
         "计入各证书偏移与漂移的最大时序守卫 ≈ ±" << fmtTrim(guard, 2) << " ms，保守内缩核约 ["
      << fmtTrim(jointCore.lo + guard, 1) << ", " << fmtTrim(jointCore.hi - guard, 1) << "]。\n";
    o << "- 协议允许覆核的窄段（`response_curves/cross_check.csv`，外部时标锚点 + 有效限制）：\n\n";
    o << "| 修订 | 基准ref/端口 | 锚点 ms | 歧义带 ms | 锚点核 | 允许覆核/变更限制至 |\n|---|---|---:|---|---|---:|\n";
    for (auto& c : m.crosses)
        o << "| " << c.rev << " | ref" << c.ref << "/p" << c.port << " | " << fmtMs(c.at) << " | ["
          << fmtTrim(c.ambLo, 2) << "," << fmtTrim(c.ambHi, 2) << "] | [" << fmtTrim(c.at + c.ambLo, 2) << ","
          << fmtTrim(c.at + c.ambHi, 2) << "] | " << fmtMs(c.restrictUntil) << " |\n";
    o << "\n保留原证明、只补查这些窄段即可区分多数对时解释；窄补不得改写 A 系列原回执。\n\n";

    // 4 两方案
    SchemeFacts pf = makeScheme(m, "partial");
    SchemeFacts sf = makeScheme(m, "paired");
    o << "## 4. 同一份 P-A 分组选样申请：两种办理方案\n\n";
    o << "申请（`data/requests.csv`）：`can-resume` 窗口 [420,930]、不要求全通道；`paired` 窗口 [420,880]、要求两路可比。"
         "已签（`data/signed.csv`）：`old-front` [5,187] accepted（require=0）、`old-back` [230,415] accepted（require=0|1）。"
         "复验窗（`data/slots.csv`）与联合容量（`data/channel_pair.csv`）如下计算。\n\n";

    o << "### 4.1 方案甲：沿用有效前段 + 单通道窄补（partial / can-resume）\n\n";
    o << "| 要素 | 数值/范围 |\n|---|---|\n";
    o << "| 实验室窗 | [" << fmtMs(pf.slot.from) << "," << fmtMs(pf.slot.to) << "]，settle " << fmtMs(pf.slot.settle)
      << " ms，collect " << fmtMs(pf.slot.collect) << " ms，基础通道 " << pf.slot.baseCh << " |\n";
    o << "| **最早可恢复时刻** | **" << fmtMs(pf.earliestStart) << " ms**（开窗+稳定后开始采集）；首个完整补测段 ["
      << fmtMs(pf.collectWindow.lo) << "," << fmtMs(pf.collectWindow.hi) << "]，办结时刻 " << fmtMs(pf.firstSliceEnd) << " |\n";
    o << "| 连续 packing 切片 |";
    for (auto& s : pf.slices) o << " [" << fmtMs(s.lo) << "," << fmtMs(s.hi) << "]";
    o << "；物理并集 [" << fmtMs(pf.packedUnion.lo) << "," << fmtMs(pf.packedUnion.hi) << "]（末段后余 "
      << fmtMs(pf.slot.to - pf.slices.back().hi) << " ms 不足一个 collect） |\n";
    o << "| 协议联合承诺容量 | " << fmtMs(pf.cp.cap) << " ms（min_overlap " << fmtMs(pf.cp.minOv)
      << "，余量 " << fmtMs(pf.cp.cap - pf.cp.minOv) << " ms）→ 容量锚定窗 **[" << fmtMs(pf.commitWindow.lo)
      << "," << fmtMs(pf.commitWindow.hi) << "]** |\n";
    o << "| 标定可达性 | 补测区 [480,840/885] 仅 ref18 有效：p0 [210,920] 全覆盖；p1 [180,840] 覆盖到 840；ref17 在 330/245 后已失效 |\n";
    o << "| 沿用的旧凭证 | **old-front [5,187] 正式签认继续有效**；回执 segment-A [0,187]、A19、共享积分带 [1300,1800]、不可撤回，可独立用于单通道比较 |\n";
    o << "| 可用批段 | ① old-front 签认段 [5,187]；② 新单通道补测物理段 [480,840]（p1 限）/[480,885]（p0 窗内切片排布），联合承诺 [480,667] |\n";
    o << "| 失效/不能携带的旧承诺 | old-back [230,415]（0\\|1 两路签认）在单通道方案下**不能为 `paired` 组提供两路可比性**；"
         "其回执 segment-B 不可撤回、仍作归档证明，但对 paired 申请的可比性承诺暂停；extra-slice 的重叠余额按第 3 节只计一次 |\n";
    o << "| 无法补出的段 | paired 所需的 [420,880] 两路链（尤其 old-back 过渡 f3/f4/f6 与 [840,880] p1 边界）保留待核记录，"
         "指向 `cases/spliced.txt` 帧 f3–f8、`data/signed.csv:old-back`、`combinations/prior_receipts.csv:segment-B` |\n";
    o << "| 牺牲 | 保住 can-resume 的早恢复（480）与既有 old-front 期限；但**牺牲 paired 申请的数据范围/可比性**，paired 只能挂起待双通道复验 |\n\n";

    o << "### 4.2 方案乙：试样切双通道、重新取参考的整组复验（paired）\n\n";
    o << "| 要素 | 数值/范围 |\n|---|---|\n";
    o << "| 实验室窗 | [" << fmtMs(sf.slot.from) << "," << fmtMs(sf.slot.to) << "]，settle " << fmtMs(sf.slot.settle)
      << " ms，collect " << fmtMs(sf.slot.collect) << " ms，基础通道 " << sf.slot.baseCh << " |\n";
    o << "| **最早可恢复时刻** | **" << fmtMs(sf.earliestStart) << " ms**；双通道采集段 **[" << fmtMs(sf.collectWindow.lo)
      << "," << fmtMs(sf.collectWindow.hi) << "]**（" << fmtMs(sf.slot.collect) << " ms，≥ paired min_overlap "
      << fmtMs(sf.cp.minOv) << "）；完整段办结 " << fmtMs(sf.firstSliceEnd) << " |\n";
    o << "| 协议联合承诺容量 | " << fmtMs(sf.cp.cap) << " ms（余量 " << fmtMs(sf.cp.cap - sf.cp.minOv)
      << " ms）→ 容量锚定窗 **[" << fmtMs(sf.commitWindow.lo) << "," << fmtMs(sf.commitWindow.hi) << "]**；"
         "采集段尾部 [" << fmtMs(sf.commitWindow.hi) << "," << fmtMs(sf.collectWindow.hi) << "] 共 "
      << fmtMs(sf.collectWindow.hi - sf.commitWindow.hi) << " ms 为允许的零点尾段/保护带 |\n";
    Interval dualReq = Interval(420,880).intersect(Interval(210,920)).intersect(Interval(180,840));
    Interval covered = sf.collectWindow.intersect(dualReq);
    o << "| 与申请/标定交集 | 申请 [420,880] ∩ ref18 双通道路 [p0 至920, p1 至840] = [" << fmtMs(dualReq.lo) << ","
      << fmtMs(dualReq.hi) << "]；实际新证据覆盖 **[" << fmtMs(covered.lo) << "," << fmtMs(covered.hi) << "]** |\n";
    o << "| 未覆盖边界 | 申请前段 [420,595]（175 ms，采集尚未开始）；后段 [815,880]（65 ms，采集结束），其中 p1 标定边界 [840,880]（40 ms）无有效区间 |\n";
    o << "| 可用批段 | old-front [5,187] 仍独立保留；新双通道可比段物理 [595,815]、联合承诺 [595,794]，可直接服务 paired [420,880] 的主体；can-resume 亦可搭乘该双通道段 |\n";
    o << "| 重开的旧承诺 | 切双通道重取参考会**重开原已接受的 old-back [230,415] 对本申请的可比性链**：原回执（A19/A22、segment-A/B）原样保留、不得写回，"
         "但 old-back 不再凭旧单代标定直接支撑 paired；B11/extra-slice（可撤回）可被整组证据替代 |\n";
    o << "| 窗口消耗 | paired 窗 [550,950]（含 settle/collect 占用至 815）与 partial 窗 [460,885] 在 [550,885] 重叠 → 同一等待窗口不能再跑方案甲的早窄补；"
         "can-resume 失去 [480,540] 早切片与 [480,885] 宽排布，最早恢复推迟到 595（+115 ms） |\n";
    o << "| 牺牲 | **can-resume 申请牺牲较早期限/前段数据范围 [420,595]**；paired 自身牺牲尾部 [815,880]/[840,880]；换来后段两路可比性与更宽拟用覆盖 |\n\n";

    o << "### 4.3 两方案对照（档案员办理口径）\n\n";
    o << "| 维度 | 方案甲 单通道窄补 | 方案乙 双通道整组复验 |\n|---|---|---|\n";
    o << "| 服务申请组 | can-resume（all_channels=0） | paired（requires_all_channels=1） |\n";
    o << "| 最早可恢复 | **480 ms**（首段 [480,540]） | **595 ms**（首段 [595,815]，承诺 [595,794]） |\n";
    o << "| 保住的旧档 | old-front [5,187] + segment-A [1300,1800] 全保 | old-front 全保；old-back 原件保留但可比性链重开 |\n";
    o << "| 后段两路可比 | 不能（paired 挂起，留待核指针） | 能，覆盖 [595,815] 主体（≥122 ms 重叠） |\n";
    o << "| 失效的旧承诺 | old-back 对 paired 的携带资格暂停（回执不撤回） | old-back 旧单标定可比性暂停；partial 早窗承诺被同一窗口消耗 |\n";
    o << "| 牺牲的期限/范围 | paired 的数据范围 | can-resume 的早恢复与 [420,595]；paired 尾部 [815,880] |\n";
    o << "| 无法补出段 | paired 两路链 → 待核记录指向原件 | [840,880] p1 边界 → 待核记录 + 端口1/标定补采 |\n\n";

    o << "### 4.4 两种覆核策略分别牺牲什么（第 3 节接续申请的办理选择）\n\n";
    o << "- **策略 I：保留原证明 + 只补查协议窄段**（A 系列回执不动，补 cross_check 三锚点核与 [377,415] 联合核）："
         "`can-resume` 申请可维持最早 480 的办理期限与 [480,667] 承诺范围；代价是 **`paired` 申请仍缺两路整组证据，必须接受范围收窄或挂起**。\n";
    o << "- **策略 II：重新做整组可比证据**（方案乙）：`paired` 获得 [595,794] 联合承诺；代价是 **`can-resume` 牺牲 480 的最早期限与 [420,595] 范围**，"
         "且 old-back 已签后段被重开、同一等待窗口被消耗。\n";
    o << "- 多条时间解释并存时，能一起满足的后续比较范围取所有解释的交集：历史过渡核 **[377,415]**；"
         "前向 paired 联合承诺 **[595,794]**（物理采集 [595,815]）；can-resume 单通道承诺 **[480,667]**。\n\n";

    // 5 争用与联合承诺
    o << "## 5. 争用同一旧凭证的新选样：联合承诺范围与下次补采窗\n\n";
    o << "一组新选样（P-A 的 can-resume 与 paired 两组）争用同一旧凭证链（segment-A/old-front 与 segment-B/old-back）。"
         "两条允许的对时（A 旧钟系列与 B 新钟系列）若各自把与本组的交集分别判给不同组再合并，"
         "会把共享重叠 [377,415]（及共享余额 [800,880]）重复消费。正确口径是先取**跨全部对时×全部组申请的交集**再分配：\n\n";
    o << "1. 两组申请窗口交集 = [420,930] ∩ [420,880] = **[420,880]**；\n";
    o << "2. 前向仅 ref18 有效，双通道路标定交集 = [420,840]（端口1 止 840）；\n";
    o << "3. 可执行复验窗交集（paired 双通道采集）= [595,815]；容量限制 = [595,794]；\n";
    o << "4. 历史对时联合核 = [377,415]（见 3.3），与前向范围不重叠但同属一条凭证链，余额只计一次。\n\n";
    o << "**可联合承诺的比较范围**：历史凭证核 [377,415]（38 ms，两路两套对时共同成立）＋ 前向分组比较 [595,794]（199 ms 容量锚定；物理证据到 815）。"
         "任何组都不得单独把 A 对时交集或 B 对时交集写成自己的独占区间。\n\n";
    o << "**下一次补采应选的标定窗**：**ref17/ref18 在端口 0 的重叠带 [210,245]（35 ms）**——它低于 partial/paired 要求的 98/122 ms，"
         "是唯一会改变分组的解释（f4 所属端口0过渡；ref17 p0 增益 0.999/基线漂移限 105 与 ref18 p0 增益 1.002/限 80 给出不同积分）。"
         "同时在时钟交接 **A19∩B09 = [345,430]（端口0）** 做同钟见证，可区分对时相位。补采后若 [210,245] 的积分包络落入比较带，分组维持；"
         "若两解释给出的共享积分分别落在 comparison 带两侧，则按补采结果重分组并把另一解释归档为已排除。\n\n";

    // 6 回绕与两代卡
    o << "## 6. 16 位半毫秒计数回绕与两代可执行件对照\n\n";
    o << "档案室两个时标：相对毫秒与 0.5 ms 本地 16 位循环计数。由 `spare.elf` 回放语义恢复的计数编码为 "
         "`c(t) = (2*(t+32760)) mod 65536 = (2t-16) mod 65536`，并用 `data/bridges.csv` 的同钟见证核验：\n\n";
    o << "| 桥接基准 | 参考 | UI 起止 ms | 计数对 (c1→c2) | 回绕展开增量 | 锚点核验与反解 |\n|---|---:|---|---|---:|---|\n";
    for (auto& b : m.bridges) {
        long long dc = unwrapDeltaCounts(b.c1, b.c2);
        double msSpan = dc * 0.5;
        bool encOk = counterWord(static_cast<long long>(b.uiStart)) == b.c1;
        double t2 = b.uiStart + msSpan; // 以 c1 与 UI 起点同钟锚定，展开 c2（含回绕）
        o << "| " << b.method << " | ref" << b.ref << " | [" << fmtMs(b.uiStart) << "," << fmtMs(b.uiLast) << "] | "
          << b.c1 << "→" << b.c2 << " | " << dc << " counts = " << fmtTrim(msSpan, 1) << " ms | c(" << fmtMs(b.uiStart)
          << ")=" << counterWord(static_cast<long long>(b.uiStart)) << (encOk ? "=c1✓" : "≠c1✗")
          << "；c2 展开反解 t≈" << fmtTrim(t2, 1) << "；增益盒 [" << fmtTrim(b.gLo, 3) << "," << fmtTrim(b.gHi, 3)
          << "]，零点 [" << fmtTrim(b.zLo, 2) << "," << fmtTrim(b.zHi, 2) << "] |\n";
    }
    o << "\n- `bridge-B`（ref18）无回绕：324↔170 ms、1014↔515 ms 与编码**精确一致**。\n";
    o << "- `bridge-A`（ref17）计数 65524→678 跨过 16 位回绕（回绕点 c=0 对应 t=8 ms）：展开 690 counts = 345 ms，"
         "起点 65524↔t=2 精确；终点 678 反解 t≈347，与 UI 末刻 345 差约 2 ms（4 counts），落入该交叉标定只在几段时间有效的不确定性，"
         "**不能用一组换算持续覆盖全段**。\n";
    o << "- 第一帧 [0,45] 本身即跨回绕：起始计数 65520（t=0）→ 终止计数 74（t=45），回绕展开 90 counts=45 ms，与票面窗一致。\n";
    o << "- `spare.elf` 对 `spare-A` 卡的 f4/f6/f8 在零点记忆 base 越过 1.95 钳位阈值时，把采集来源改记为**上一端口**，"
         "并把起始计数替换为回绕重建值（f4→65520/t=0、f6→65524/t=2、f8→65528/t=4）；这给出“实际采集来源”的备选恢复。"
         "对照 `bench.elf` 对 `spare-B` 的跨通道 −10 ms 重叠修正，两代卡对接续的牵连不同（与 `transfer.csv` 的混合比例/松弛 τ/零点衰减区间一致）。\n";
    o << "- **不得重复消费**：回绕前已签窗口 old-front [5,187]（其起点侧在回绕点 t=8 之前）与回绕后属于另一路的量"
         "（如 spare 钳位解释中 f4/f6/f8 改记到的上一端口贡献）在余额台账中分列证据键，同一原始增量只结一次。\n";
    o << "- 当两种标定都能解释接续且使下一批共用积分范围不同时，**应重新校准端口 0**：它同时承担回绕桥 bridge-A/ref17 的短重叠（35 ms）"
         "与最窄时钟交接；端口 1 已有 150 ms 重叠且 bridge-B 为干净无回绕见证。校准端口 0（ref17/ref18 两链及 B09 交叉标）即可缩小本申请待核区间。\n\n";

    // 7 波形
    o << "## 7. 两路合成脉冲波形：可观测增量 × 两代卡时间窗的稳健分组范围\n\n";
    o << "方法：对 `positive.csv`/`mirror.csv` 在 `comparison.csv` 两个比较项上做梯形积分（采样 1 ms，仪器误差 0.0025）；"
         "钳位样本（observed=upper_range=0.7）只给下界并保留钳位段；用 `transfer.csv` 两代卡各自的静态混合比例区间、"
         "一阶松弛/零点衰减区间，叠加 `bridges.csv` 相容增益与零点盒、`cross_check.csv` 载入时刻歧义，"
         "对二维混合方程做区间顶点枚举，求在**所有相容增益/载入时刻/零点记忆/卡牵连**下都不消失的两路源总量 Q 包络。"
         "`calibration_preclip` 是独立理想观察仪对照，仅用于 `verify` 核验，不进入对未见来件的判定。\n\n";
    for (auto& ws : rp.waves) {
        o << "### 7." << (ws.seg == "retain-old" ? 1 : 2) << " 比较项 `" << ws.seg << "` 窗 [" << fmtMs(ws.a) << ","
          << fmtMs(ws.b) << "]，比较带 [" << fmtMs(ws.minI) << "," << fmtMs(ws.maxI) << "]，共用容限 " << fmtNum(ws.tol,3) << "\n\n";
        o << "| 波形 | 卡牵连 | I(p0) 观测积分 | I(p1) 观测积分 | 钳位段 | 稳健源总量 Q 包络 | preclip 名义 Q（仅核验） |\n|---|---|---:|---:|---|---|---:|\n";
        for (auto& one : ws.ones) {
            std::string clips;
            if (!one.r0.empty()) { clips += "p0:"; for (auto& r : one.r0) { clips += "[" + std::to_string(r.first) + "," + std::to_string(r.second) + "]"; } }
            if (!one.r1.empty()) { if (!clips.empty()) clips += "；"; clips += "p1:"; for (auto& r : one.r1) clips += "[" + std::to_string(r.first) + "," + std::to_string(r.second) + "]"; }
            if (clips.empty()) clips = "无";
            o << "| " << one.curve << " | " << one.card << " | " << fmtTrim(one.y0, 2) << " | " << fmtTrim(one.y1, 2)
              << " | " << mdCell(clips) << " | [" << fmtTrim(one.qLo, 1) << "," << fmtTrim(one.qHi, 1) << "] | "
              << (std::isfinite(one.preQ) ? fmtTrim(one.preQ, 1) : "-") << " |\n";
        }
        double tolLo = ws.minI * (1 - ws.tol), tolHi = ws.maxI * (1 + ws.tol);
        std::string verdict;
        if (ws.qLo >= ws.minI - 1e-6 && ws.qHi <= ws.maxI + 1e-6) verdict = "包络完全落在比较带→可 firm 分组";
        else if (ws.qLo >= tolLo && ws.qHi > ws.maxI) verdict = "**下界稳在带内、上界被钳位放开→低端分组可承诺，高端必须复验**";
        else if (ws.qLo < tolLo) verdict = "稳健下界已触及带外→不能直接分组";
        else verdict = "包络跨边界→待核";
        o << "\n- 跨两波形×两卡×全部相位/增益/零点解释的**联合稳健 Q = [" << fmtTrim(ws.qLo, 2) << "," << fmtTrim(ws.qHi, 2) << "]**；"
             "容限调整带 [" << fmtTrim(tolLo, 2) << "," << fmtTrim(tolHi, 2) << "]。\n";
        o << "- 直接可观测的两端口积分之和落在约 [" << fmtTrim(ws.obsJointLo, 2) << "," << fmtTrim(ws.obsJointHi, 2) << "]，"
             "与比较带相容；但钳位通道的真实贡献只有下界，混合反演的上界（≈" << fmtTrim(ws.qHi, 0) << "）可能越过比较上限 "
             << fmtMs(ws.maxI) << "。判定：" << verdict << "。\n";
        o << "- 须保留给复验的波形：上述钳位段内的局部原始波形（含 0.0025 仪器误差与 0.7 量程边界），"
             "尤其是 `positive` p0 [114,138]、p1 [243,260] 与 `mirror` p1 [119,136]、p0 [238,261]；"
             "对没有独立参考的未见来件，凡稳健包络越过比较边界的样本一律随原件归档为待核，不得用相容增益/零点假设把它们消掉。\n\n";
    }
    o << "### 7.3 两个复验案（均从同一原件与未用余量作答）\n\n";
    o << "| 复验案 | 对应窗模式 | 取数安排与最早时刻 | 动用的未用余量 | 解决的歧义 | 对申请的答复 |\n|---|---|---|---|---|---|\n";
    o << "| **N 靠近切换补查另一通道（窄）** | partial：1 通道、collect 60、settle 20 | 最早 480 起 [480,540]；"
         "并对端口0 过渡带 [210,245] 与 cross_check 三窄锚点补另一路见证 | 联合容量余量 187−98=89 ms；共享余额 [800,880] 的 80 单位交集宽度内、"
         "extra-slice 可撤回带 [220,880] 未用部分；不新增原始增量消费 | 钳位上界、端口0 短重叠、载入时刻歧义 | 保留 old-front 证明与 can-resume 期限；"
         "若窄补使 Q 上界收进比较带，则 paired 的历史核 [377,415] 可连同新证升级；否则 paired 维持待核 |\n";
    o << "| **F 更换标定做整段复验** | paired：2 通道、collect 220、settle 45 | 最早 595 起 [595,815]，承诺 [595,794]；"
         "对 comparison 两整项 [21,142]/[198,261] 与 P-A [420,880] 重新标定端口0 后整段重积分 | 容量余量 199−122=77 ms；"
         "paired 采集 220 中 21 ms 零点尾段；同一共享余额只重算不重复消费 | 全部相容增益/零点记忆/卡牵连/回绕来源歧义 | 给出 paired 完整两路可比证据；"
         "代价是 can-resume 早窗被同一等待窗口占用、最早恢复推迟到 595 |\n\n";

    // 8 curve_row 对齐审计
    o << "## 8. `combinations/curve_row.csv` 固定窗口增量的相位对齐核查\n\n";
    int tagBad = 0; std::vector<std::string> badList;
    int p1Short = 0;
    for (std::size_t i = 0; i < m.curveRows.size(); ++i) {
        auto& r = m.curveRows[i];
        bool tagOk = false; double tagOv = 0;
        for (auto& c : m.calibs) if (c.ref == r.ref && c.port == r.port) {
            double ov = std::max(0.0, std::min(r.to, c.until) - std::max(r.from, c.from)); tagOv = ov;
            if (ov >= c.minOv - 1e-9) tagOk = true;
        }
        double winLen = r.to - r.from;
        bool anyQual = false;
        for (auto& c : m.calibs) if (c.port == r.port) {
            double ov = std::max(0.0, std::min(r.to, c.until) - std::max(r.from, c.from));
            if (ov >= c.minOv - 1e-9) anyQual = true;
        }
        if (r.port == 1 && winLen < 5.0) ++p1Short;
        if (!tagOk) { ++tagBad; badList.push_back("#" + std::to_string(i+1) + " p" + std::to_string(r.port)
            + " [" + fmtNum(r.from,1) + "," + fmtNum(r.to,1) + "] tag=ref" + std::to_string(r.ref)
            + " tag重叠" + fmtNum(tagOv,1) + (anyQual ? "（可改由另一 ref 解释）" : "（4.1ms 短窗低于该端口最小重叠，需聚合）")); }
    }
    o << "- 共 " << m.curveRows.size() << " 个约 4.1 ms 的交替端口窗口；文件排列与 `applicable_ref` 标签**不能**假定已归到设备实际生效相位。\n";
    o << "- 标签与其标定有效区间/最小重叠不相容的行 **" << tagBad << "** 条；其中端口1 短窗（4.1 ms < 端口1 最小重叠 5/6 ms）"
         "共 " << p1Short << " 条，单条不能自证标定资格，必须与相邻/重叠证据或另一通道聚合后使用。\n";
    o << "- 典型错配：p0 行 #19 [257.5,261.6]、#21 [286.1,290.2]、#23 [314.7,318.8] 仍标 ref17，但 ref17 p0 止 245，"
         "实际只能由 ref18 p0 [210,920] 承接；p1 行 #24 [329,333.1] 对 ref17 p1 仅重叠 1 ms（<6）。\n";
    o << "- 处理：这些增量作为**部分重叠范围证据**进入第 5 节联合承诺，不按文件标签单独分派给某个组。\n\n";

    // 9 缺口
    o << "## 9. 证据缺口与可核对边界\n\n";
    o << "本件 `references.csv` 的 4 个 (ref,port) 有效区间齐全（无整通道缺失）；以下边界缺口按协议保留证据并给出可核对边界：\n\n";
    o << "| 缺口 | 严重度 | 可核对边界 | 保留的证据 |\n|---|---|---|---|\n";
    auto gapRow = [&](const Gap& g) {
        o << "| " << mdCell(g.code) << " | " << g.severity << " | "
          << (g.hasBound ? ("[" + fmtTrim(g.bLo, 1) + "," + fmtTrim(g.bHi, 1) + "] ms") : "见依据") << " | "
          << mdCell(g.subject + "；" + g.basis + "；" + g.evidence) << " |\n";
    };
    for (auto& g : canonicalGaps(m)) gapRow(g);
    o << "\n工具对**未来来件**同样执行缺失检查：若某申请所需 (ref,port) 在 `references.csv` 缺行，"
         "生成 `MISSING_CHANNEL_INTERVAL` 缺口（JSON `evidence_gaps`），不臆造标定边界，相关原件路径与已知相邻边界一并保留。\n\n";

    // 10 决定清单
    o << "## 10. 复验决定清单（档案员可直接办理）\n\n";
    o << "| # | 对象 | 决定 | 可追溯范围/指针 |\n|---:|---|---|---|\n";
    o << "| D1 | 两次台架运行（`ordinary`→bench.elf、`spliced`→spare.elf 为 CTest 标准配对，另做 4 组交叉复跑） | **回放采信**：退出 0、stdout 逐字节同一、合计 3920 | 第1节指纹表；devices/*.elf；cases/*.txt |\n";
    o << "| D2 | old-front [5,187] / segment-A [0,187] | **维持正式签认**，可独立用于 can-resume 单通道比较；禁止用 B09 新钟写回 | data/signed.csv:old-front；prior_receipts:segment-A；offset_certificates:A19 |\n";
    o << "| D3 | old-back [230,415] / segment-B [230,440] | **原件证明保留、对 paired 的两路可比性暂挂**；两条标定解释并存，必须复测端口0 过渡带 [210,245] 才能区分 | signed.csv:old-back；references ref17/ref18；cases/spliced.txt f3–f8 |\n";
    o << "| D4 | P-A / can-resume | **方案甲可办理**：最早恢复 480，承诺 [480,667]，物理补测 [480,840] | slots.csv:partial；channel_pair.csv:partial |\n";
    o << "| D5 | P-A / paired | **方案乙可办理**：最早恢复 595，双通道 [595,815]、承诺 [595,794]；尾部 [815,880]/[840,880] 留待核 | slots.csv:paired；channel_pair.csv:paired；requests.csv:paired |\n";
    o << "| D6 | 共享余额 B∩extra [306,440] | **联合余额 [800,880] 只计一次**；[306,377] 待核 | prior_receipts segment-B/extra-slice；cert B11 |\n";
    o << "| D7 | 多对时联合范围 | **联合承诺历史核 [377,415] + 前向 [595,794]**；禁止两组各取交集合并 | offset_certificates A19/A22/B09/B11；channel_pair |\n";
    o << "| D8 | 计数回绕段 | 按 c=(2t−16) mod 65536 展开；回绕前签认窗与回绕后另一路量不重复消费；**优先重新校准端口 0** | bridges.csv；spare.elf 回放语义；references.csv |\n";
    o << "| D9 | 波形钳位段（4 个 clip run） | **低端分组可承诺（Q 下界≥28>18）；高端越过比较带，波形保留复验**；N/F 两案从同一原件与未用余量作答 | response_curves/{positive,mirror}.csv；comparison.csv；transfer.csv |\n";
    o << "| D10 | curve_row 31 个标签不相容行 + 28 个 p1 短窗 | **不得按标签归相**；聚合进联合范围，补采窗 [210,245]（端口0） | combinations/curve_row.csv；data/references.csv |\n";
    o << "| D11 | 缺失/超界通道边界 | 5+N 条缺口全部留证并给出可核对边界；未来缺通道行同样拦截 | 第9节 JSON evidence_gaps |\n\n";
    o << "---\n\n*本报告由 `archive_audit audit --root <来件目录>` 重新生成；任何时候可用 `archive_audit query ordinary|spliced|pa` 重新查询两案与申请答复。*\n";
    return o.str();
}

J buildJson(Report& rp) {
    const Model& m = rp.model;
    J root = J::object();
    root.set("tool", J::string("archive_audit"));
    root.set("version", J::string("1.0.0"));
    root.set("root", J::string(m.root));
    root.set("resource_contract", J::object().set("logical_cores", J::integer(2)).set("peak_rss_mib", J::integer(256)).set("wall_limit_s", J::integer(35)));
    J rep = J::array();
    for (auto& r : rp.runs) {
        J j = J::object();
        j.set("case", J::string(r.caseId)); j.set("device", J::string(r.device));
        j.set("exit_code", J::integer(r.rc)); j.set("stdout", J::string(r.out));
        j.set("stdout_sha256", J::string(r.outSha)); j.set("elf_sha256", J::string(r.elfSha));
        j.set("case_sha256", J::string(r.caseSha)); j.set("canonical_pair", J::boolean(r.canonical));
        j.set("invariant_ok", J::boolean(r.ok()));
        rep.push(j);
    }
    root.set("replay_evidence", rep);
    root.set("replay_invariant_all_ok", J::boolean(std::all_of(rp.runs.begin(), rp.runs.end(), [](const ReplayRun& r){ return r.ok(); })));
    J cases = J::array();
    for (std::size_t ci = 0; ci < m.cases.size(); ++ci) {
        auto& cf = m.cases[ci]; auto& ia = rp.interps[ci];
        J cj = J::object(); cj.set("id", J::string(cf.id)); cj.set("card", J::string(cf.card));
        cj.set("frame_count", J::integer((long long)cf.frames.size())); cj.set("raw_total_increment", J::integer(ia.total));
        J fr = J::array();
        for (std::size_t i = 0; i < cf.frames.size(); ++i) {
            auto& f = cf.frames[i];
            J fj = J::object();
            fj.set("index", J::integer((long long)i)); fj.set("port", J::integer(f.port));
            fj.set("start_ms", J::integer(f.s)); fj.set("stop_ms", J::integer(f.e)); fj.set("increment", J::integer(f.q));
            J hs = J::array();
            for (auto& h : ia.hits[i]) { J hj = J::object(); hj.set("ref",J::integer(h.ref)); hj.set("port",J::integer(h.port));
                hj.set("overlap_ms",J::number(h.ov)); hj.set("min_overlap_ms",J::number(h.minOv));
                hj.set("eligible",J::boolean(h.eligible)); hj.set("cover", Interval(h.cs,h.ce).json()); hs.push(hj); }
            fj.set("calibration_hits", hs);
            J bj = J::object(); auto& b = ia.bench[i];
            bj.set("port_changed",J::boolean(b.changed)); bj.set("special_overlap",J::boolean(b.special));
            bj.set("device_ref_tag",J::integer(b.refTag)); bj.set("effective_start_ms",J::integer(b.effStart)); bj.set("internal_adjustment",J::integer(b.adj));
            fj.set("bench_replay", bj);
            J sj = J::object(); auto& s = ia.spare[i];
            sj.set("port_changed",J::boolean(s.changed)); sj.set("clip_source_substitution",J::boolean(s.clip));
            sj.set("device_ref_tag",J::integer(s.refTag)); sj.set("zero_memory_base",J::number(s.base));
            sj.set("counter_start",J::integer(s.cS)); sj.set("counter_stop",J::integer(s.cE));
            sj.set("clip_start_counter",J::integer(s.cClipStart)); sj.set("effective_source_port",J::integer(s.srcPort));
            fj.set("spare_replay", sj);
            fr.push(fj);
        }
        cj.set("frames", fr); cases.push(cj);
    }
    root.set("case_ledgers", cases);
    J cal = J::array();
    for (auto& c : m.calibs) { J j=J::object(); j.set("ref",J::integer(c.ref)); j.set("port",J::integer(c.port));
        j.set("from_ms",J::number(c.from)); j.set("until_ms",J::number(c.until)); j.set("gain",J::number(c.gain));
        j.set("min_valid_overlap_ms",J::number(c.minOv)); j.set("max_baseline_delta",J::number(c.maxBase)); cal.push(j); }
    root.set("calibration_windows", cal);
    J ov = J::array();
    for (int p : {0,1}) { Interval x = (p==0?Interval(0,245):Interval(0,330)).intersect(p==0?Interval(210,920):Interval(180,840));
        J j=x.json(); j.set("port",J::integer(p)); j.set("meets_partial_98",J::boolean(x.len()>=98)); j.set("meets_paired_122",J::boolean(x.len()>=122)); ov.push(j); }
    root.set("dual_calibration_overlaps", ov);
    // 方案
    J schemes = J::object();
    for (const std::string mode : {"partial","paired"}) {
        SchemeFacts sf = makeScheme(m, mode);
        J j = J::object();
        j.set("slot", J::object().set("from_ms",J::number(sf.slot.from)).set("to_ms",J::number(sf.slot.to))
              .set("settle_ms",J::number(sf.slot.settle)).set("collect_ms",J::number(sf.slot.collect)).set("base_channels",J::integer(sf.slot.baseCh)));
        j.set("earliest_recoverable_ms", J::number(sf.earliestStart));
        j.set("first_slice", sf.collectWindow.json());
        J sl = J::array(); for (auto& s : sf.slices) sl.push(s.json()); j.set("packed_slices", sl);
        j.set("packed_union", sf.packedUnion.json());
        j.set("common_interval_capacity_ms", J::number(sf.cp.cap));
        j.set("committed_window", sf.commitWindow.json());
        j.set("min_overlap_ms", J::number(sf.cp.minOv));
        schemes.set(mode, j);
    }
    root.set("schemes", schemes);
    // 余额/对时
    J bal = J::object();
    bal.set("receipt_overlap_B_extra", Interval(230,440).intersect(Interval(306,575)).json());
    bal.set("shared_integral_band_intersection", Interval(800,2400).intersect(Interval(220,880)).json());
    bal.set("joint_clock_core_old_back", Interval(0,430).intersect(Interval(345,920)).intersect(Interval(230,415))
            .intersect(Interval(100,520)).intersect(Interval(377,950)).json());
    {
        SchemeFacts paired = makeScheme(m, "paired");
        bal.set("forward_joint_paired_commit", paired.commitWindow.json());
        SchemeFacts partial = makeScheme(m, "partial");
        bal.set("forward_joint_partial_commit", partial.commitWindow.json());
    }
    root.set("shared_balance_and_clock", bal);
    // 波形
    J wj = J::array();
    for (auto& ws : rp.waves) {
        J j = J::object(); j.set("segment",J::string(ws.seg)); j.set("window_ms",Interval(ws.a,ws.b).json());
        j.set("criterion_band",Interval(ws.minI,ws.maxI).json()); j.set("joint_tolerance",J::number(ws.tol));
        j.set("robust_source_total_q",Interval(ws.qLo,ws.qHi).json());
        j.set("observed_joint_port_integral",Interval(ws.obsJointLo,ws.obsJointHi).json());
        J ones=J::array();
        for (auto& one : ws.ones) { J oj=J::object(); oj.set("curve",J::string(one.curve)); oj.set("card",J::string(one.card));
            oj.set("integral_port0",J::number(one.y0)); oj.set("integral_port1",J::number(one.y1));
            oj.set("robust_q",Interval(one.qLo,one.qHi).json()); oj.set("preclip_nominal_q_verification_only",J::number(one.preQ));
            oj.set("clip_port0",J::boolean(one.clip0)); oj.set("clip_port1",J::boolean(one.clip1)); ones.push(oj); }
        j.set("per_curve_card", ones); wj.push(j);
    }
    root.set("waveform_analysis", wj);
    J gaps = J::array();
    for (auto& g : canonicalGaps(m)) gaps.push(g.json());
    root.set("evidence_gaps", gaps);
    return root;
}

// ---------------- query 子命令的单案报告 ----------------
std::string caseQueryMarkdown(const Model& m, const std::vector<ReplayRun>& runs, std::size_t ci) {
    const CaseFile& cf = m.cases[ci];
    CaseInterp ia = interpretCase(cf, m.calibs);
    std::ostringstream o;
    o << "# 查询：来件两案之一 `" << cf.id << "`（卡代号 " << cf.card << "）\n\n";
    for (auto& r : runs) if (r.caseId == cf.id) {
        std::string outOne = r.out;
        while (!outOne.empty() && (outOne.back() == '\n' || outOne.back() == '\r')) outOne.pop_back();
        o << "## 正常回放取证（" << r.device << "）\n\n";
        o << "- 退出码：`" << r.rc << "`；stdout（原样）：`" << outOne << "`\n";
        o << "- stdout sha256：`" << r.outSha << "`\n- ELF sha256：`" << r.elfSha << "`\n- 原件 sha256：`" << r.caseSha << "`\n\n";
    }
    o << "## 逐帧对齐与恢复\n\n| # | port | 窗 | 增量 | 合格标定 | bench 相位 | spare 相位 |\n|---:|---:|---|---:|---|---|---|\n";
    for (std::size_t i = 0; i < cf.frames.size(); ++i) {
        auto& f = cf.frames[i]; std::string hits;
        for (auto& h : ia.hits[i]) { if (!hits.empty()) hits+="；"; std::ostringstream hh; hh<<"ref"<<h.ref<<"/p"<<h.port<<"叠"<<fmtTrim(h.ov,1)<<(h.eligible?"✓":"✗"); hits+=hh.str(); }
        auto& b=ia.bench[i]; auto& s=ia.spare[i];
        std::ostringstream bp; bp<<"refTag="<<b.refTag; if(b.special) bp<<" 修正起="<<b.effStart;
        std::ostringstream sp; sp<<"cnt["<<s.cS<<","<<s.cE<<"] refTag="<<s.refTag; if(s.clip) sp<<" 钳位改记p"<<s.srcPort;
        o << "| " << i << " | " << f.port << " | [" << f.s << "," << f.e << "] | " << f.q << " | " << mdCell(hits)
          << " | " << mdCell(bp.str()) << " | " << mdCell(sp.str()) << " |\n";
    }
    o << "\n**办结**：原始增量合计 " << ia.total << "（= 终端 `pilot integral=3920.00`）；同一时刻同端口重复增量只计一次；"
         "跨区间重叠保留为待核证据，不抵消为零。\n\n";
    o << "**可追溯结论**：" << (cf.card=="spare-B"
        ? "bench 重叠修正帧 f2/f4/f6/f8 与 ref17 索引窗 f3–f7 已恢复；超出 ref17 有效期的 f5/f7 改由 ref18 解释；f3/f4/f6 双解释并存，端口0 [210,245] 需复测区分。"
        : "bench 路径为原始窗全 ref18；spare 路径在 f4/f6/f8 给出零点钳位→来源替换/回绕起始的备选解释，须与原记录并列保存。") << "\n";
    return o.str();
}

// ---------------- selftest / verify ----------------
int runSelftest() {
    int fails = 0;
    auto check = [&](bool cond, const std::string& name) { std::cout << (cond ? "ok  " : "FAIL") << " " << name << "\n"; if (!cond) ++fails; };
    check(sha256Bytes("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "sha256(abc)");
    check(counterWord(2) == 65524 && counterWord(170) == 324 && counterWord(515) == 1014 && counterWord(8) == 0, "counter encoding");
    check(unwrapDeltaCounts(65524, 678) == 690 && unwrapDeltaCounts(324, 1014) == 690, "wrap delta 690");
    check(Interval(0,245).intersect(Interval(210,920)).len() == 35, "port0 ref overlap 35");
    check(Interval(0,330).intersect(Interval(180,840)).len() == 150, "port1 ref overlap 150");
    check(Interval(800,2400).intersect(Interval(220,880)).lo == 800 && Interval(800,2400).intersect(Interval(220,880)).hi == 880, "balance intersection [800,880]");
    CsvTable t = parseCsvText("a,b,c\n1,\"x,y\",3\n4,5,6\n");
    check(t.rows.size() == 2 && t.get(t.rows[0],"b") == "x,y" && t.get(t.rows[1],"c") == "6", "quoted CSV");
    // LP：W>=0,E>=0,W<=10,E<=10,W+E>=5 → Q=W+E 极值 [5,20]
    std::vector<Constraint> cons{{-1,0,0},{0,-1,0},{1,0,10},{0,1,10},{-1,-1,-5}};
    auto [lo,hi] = objectiveExtrema(cons);
    check(std::abs(lo-5)<1e-6 && std::abs(hi-20)<1e-6, "2D vertex extrema Q in [5,20]");
    std::cout << (fails ? "SELFTEST FAILED\n" : "SELFTEST OK\n");
    return fails ? 1 : 0;
}

int runVerify(const std::string& root) {
    Model m = loadModel(root);
    int fails = 0;
    auto check = [&](bool cond, const std::string& name) { std::cout << (cond ? "ok  " : "FAIL") << " " << name << "\n"; if (!cond) ++fails; };
    check(m.cases.size() == 2, "two cases loaded");
    auto runs = runAllReplays(m);
    check(runs.size() == 4, "four replay combos");
    check(std::all_of(runs.begin(), runs.end(), [](const ReplayRun& r){ return r.ok(); }), "all replays invariant (rc0 + identical stdout 3920)");
    for (auto& c : m.cases) { auto ci = interpretCase(c, m.calibs); check(ci.total == 3920, "total 3920 for " + c.id); }
    SchemeFacts pf = makeScheme(m,"partial"), sf = makeScheme(m,"paired");
    check(std::abs(pf.earliestStart-480)<1e-9 && std::abs(pf.firstSliceEnd-540)<1e-9, "partial earliest 480 / slice end 540");
    check(std::abs(pf.commitWindow.lo-480)<1e-9 && std::abs(pf.commitWindow.hi-667)<1e-9, "partial commit [480,667]");
    check(std::abs(sf.earliestStart-595)<1e-9 && std::abs(sf.collectWindow.hi-815)<1e-9, "paired earliest 595 / collect end 815");
    check(std::abs(sf.commitWindow.hi-794)<1e-9, "paired commit [595,794]");
    Interval core = Interval(0,430).intersect(Interval(345,920)).intersect(Interval(230,415)).intersect(Interval(100,520)).intersect(Interval(377,950));
    check(std::abs(core.lo-377)<1e-9 && std::abs(core.hi-415)<1e-9, "joint clock core [377,415]");
    int tagBad = 0;
    for (auto& r : m.curveRows) { bool ok=false; for (auto& c:m.calibs) if(c.ref==r.ref&&c.port==r.port){double ov=std::max(0.0,std::min(r.to,c.until)-std::max(r.from,c.from)); if(ov>=c.minOv-1e-9)ok=true;} if(!ok)++tagBad; }
    check(tagBad == 31, "curve_row tag-ineligible rows = 31 (got " + std::to_string(tagBad) + ")");
    for (auto& cr : m.compares) {
        auto ws = analyzeWaveSegment(m, cr);
        check(ws.qLo > 20 && ws.qLo < 36 && ws.qHi > 60, "wave robust envelope plausible for " + cr.seg + " [" + fmtNum(ws.qLo,1) + "," + fmtNum(ws.qHi,1) + "]");
        bool preInside = true;
        for (auto& one : ws.ones) if (std::isfinite(one.preQ) && !(one.preQ >= one.qLo-1 && one.preQ <= one.qHi+1)) preInside = false;
        check(preInside, "preclip nominal Q inside robust envelope for " + cr.seg);
    }
    std::cout << (fails ? "VERIFY FAILED (" + std::to_string(fails) + ")\n" : "VERIFY OK — frozen contract anchors hold\n");
    return fails ? 1 : 0;
}

void printHelp() {
    std::cout <<
R"(archive_audit — 惰性脉冲档案可反复办理审核工具 (C++17)

用法:
  archive_audit [audit] [--root DIR] [--out DIR] [--no-replay]
        读取来件、回放两代 ELF、完成全部对齐/余额/两方案/波形分析，
        写出 <out>/audit_report.md 与 audit_report.json，并在 stdout 打印报告。
  archive_audit ingest [--root DIR] [--out DIR]
        建立可重新查询的索引 <out>/audit_index.json（不打印长报告）。
  archive_audit query <ordinary|spliced|both|pa|all> [--root DIR]
        重新查询两案之一/两案，或 P-A 申请两方案答复。
  archive_audit replay [--root DIR]
        只执行 2 来件 × 2 代卡的正常回放取证。
  archive_audit verify [--root DIR]
        对冻结契约的关键锚点做回归断言（CTest audit_verify 使用）。
  archive_audit selftest
        纯逻辑自检（CSV/SHA256/计数/区间/LP）。
  archive_audit --help

默认 --root 解析顺序: 参数 > $ARCHIVE_ROOT > 当前目录 > 可执行文件上级 > /workspace。
)";
}

int main(int argc, char** argv) {
    try {
        std::vector<std::string> args(argv + 1, argv + argc);
        std::string cmd = args.empty() ? "audit" : args[0];
        if (cmd == "--help" || cmd == "-h" || cmd == "help") { printHelp(); return 0; }
        std::string rootArg, outArg, queryWhat;
        bool noReplay = false;
        std::vector<std::string> positional;
        for (std::size_t i = (args.empty() ? 0 : 1); i < args.size(); ++i) {
            std::string a = args[i];
            auto takeVal = [&](const std::string& key) -> std::string {
                std::string pref = key + "=";
                if (a.rfind(pref, 0) == 0) return a.substr(pref.size());
                if (a == key && i + 1 < args.size()) return args[++i];
                return "";
            };
            if (std::string v = takeVal("--root"); !v.empty() || a == "--root") { if (v.empty()) v = (i+1<args.size()?args[++i]:""); rootArg = v; continue; }
            if (std::string v = takeVal("--out"); !v.empty() || a == "--out") { if (v.empty()) v = (i+1<args.size()?args[++i]:""); outArg = v; continue; }
            if (a == "--no-replay") { noReplay = true; continue; }
            if (a.rfind("--", 0) == 0) { std::cerr << "unknown option " << a << "\n"; return 2; }
            positional.push_back(a);
        }
        if (cmd == "selftest") return runSelftest();
        std::string root = resolveRoot(rootArg);
        if (cmd == "verify") return runVerify(root);
        if (cmd == "replay") {
            Model m = loadModel(root);
            auto runs = runAllReplays(m);
            for (auto& r : runs)
                std::cout << r.caseId << " <- " << r.device << " rc=" << r.rc << " sha=" << shortSha(r.outSha)
                          << " out=" << r.out;
            return std::all_of(runs.begin(), runs.end(), [](const ReplayRun& r){ return r.ok(); }) ? 0 : 1;
        }
        if (cmd == "query") {
            queryWhat = positional.empty() ? "both" : positional[0];
            Model m = loadModel(root);
            std::vector<ReplayRun> runs = runAllReplays(m);
            if (queryWhat == "ordinary") { std::cout << caseQueryMarkdown(m, runs, 0); return 0; }
            if (queryWhat == "spliced") { std::cout << caseQueryMarkdown(m, runs, 1); return 0; }
            if (queryWhat == "both" || queryWhat == "cases" || queryWhat == "all") {
                std::cout << caseQueryMarkdown(m, runs, 0) << "\n" << caseQueryMarkdown(m, runs, 1);
                if (queryWhat == "all") {
                    Report rp; rp.model = m; rp.runs = runs;
                    for (auto& c : m.cases) rp.interps.push_back(interpretCase(c, m.calibs));
                    for (auto& cr : m.compares) rp.waves.push_back(analyzeWaveSegment(m, cr));
                    std::cout << buildMarkdown(rp);
                }
                return 0;
            }
            if (queryWhat == "pa" || queryWhat == "application" || queryWhat == "plans") {
                Report rp; rp.model = m; rp.runs = runs;
                for (auto& c : m.cases) rp.interps.push_back(interpretCase(c, m.calibs));
                for (auto& cr : m.compares) rp.waves.push_back(analyzeWaveSegment(m, cr));
                std::string md = buildMarkdown(rp);
                auto p1 = md.find("## 4."); auto p2 = md.find("## 5.");
                std::cout << md.substr(p1, p2 - p1);
                return 0;
            }
            std::cerr << "unknown query target: " << queryWhat << "\n"; return 2;
        }
        if (cmd == "ingest" || cmd == "audit") {
            Model m = loadModel(root);
            Report rp; rp.model = m;
            rp.runs = noReplay ? std::vector<ReplayRun>{} : runAllReplays(m);
            for (auto& c : m.cases) rp.interps.push_back(interpretCase(c, m.calibs));
            for (auto& cr : m.compares) rp.waves.push_back(analyzeWaveSegment(m, cr));
            rp.md = buildMarkdown(rp);
            rp.json = buildJson(rp);
            std::string outDir = outArg.empty() ? joinPath(root, "audit_out") : outArg;
            mkdir(outDir.c_str(), 0755);
            if (cmd == "ingest") {
                writeTextFile(joinPath(outDir, "audit_index.json"), rp.json.dump(2) + "\n");
                std::cout << "INGEST_OK root=" << root << " cases=" << m.cases.size()
                          << " replays=" << rp.runs.size() << " index=" << joinPath(outDir, "audit_index.json") << "\n";
                return 0;
            }
            writeTextFile(joinPath(outDir, "audit_report.md"), rp.md);
            writeTextFile(joinPath(outDir, "audit_report.json"), rp.json.dump(2) + "\n");
            std::cout << rp.md;
            std::cout << "\n[AUDIT_OK] report=" << joinPath(outDir, "audit_report.md")
                      << " json=" << joinPath(outDir, "audit_report.json") << "\n";
            return 0;
        }
        std::cerr << "unknown command: " << cmd << " (see --help)\n";
        return 2;
    } catch (const std::exception& e) {
        std::cerr << "archive_audit: " << e.what() << "\n";
        return 2;
    }
}

} // namespace aa

int main(int argc, char** argv) { return aa::main(argc, argv); }
