// SPDX-License-Identifier: MIT
// vm_face_lifecycle: HOST dev / operator tool for the face-data lifecycle. Works on DIRECTORIES (copies), never on a player.
//
//   vm_face_lifecycle make   --faces-root DIR --faces N [--sessions S] [--dim D] [--crops] [--seed X]     SYNTHETIC faces.db built through the real FaceIndex API
//   vm_face_lifecycle purge  --faces-root DIR [--pop-root DIR] --session SID [--scope faces|faces+history|faces+history+checkpoints]
//                            [--execute --confirm "purge session"] [--approval-ref REF] [--reason TEXT] [--hold SID]... [--min-history-days N] [--min-checkpoint-days N]
//        default = DRY RUN (a preview; changes nothing); the report is printed as JSON; the audit trail is <faces-root>/purge/purge_audit.jsonl
//   vm_face_lifecycle recover --faces-root DIR [--pop-root DIR]                                            roll forward interrupted purges from the journal
//   vm_face_lifecycle vacuum --faces-root DIR [--min-free-ratio R] [--min-free-bytes B] [--force]          deferred space reclamation (timed)
//   vm_face_lifecycle stats  --faces-root DIR                                                              size, free pages, counts
//
// All data produced by `make` is random synthetic vectors (no face, no model). Nothing here uses or creates real biometric data.
#include "visualmemory/face_index.h"
#include "visualmemory/pop.h"
#include "visualmemory/session_purge.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

using namespace visualmemory;
namespace fs = std::filesystem;

static double ms_since(std::chrono::steady_clock::time_point t) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(); }
// bytes handed to write() by this process so far (device independent: the same on a host disk and on an SD card; includes the rollback journal)
static unsigned long long io_wchar() {
    FILE* f = std::fopen("/proc/self/io", "r"); if (!f) return 0;
    char line[160]; unsigned long long v = 0;
    while (std::fgets(line, sizeof(line), f)) if (std::sscanf(line, "wchar: %llu", &v) == 1) break;
    std::fclose(f); return v;
}
static std::string jesc(const std::string& s) { std::string o; for (char c : s) { if (c == '"' || c == '\\') o += '\\'; o += c; } return o; }

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: vm_face_lifecycle make|purge|recover|vacuum|stats --faces-root DIR ...\n"); return 2; }
    const std::string cmd = argv[1];
    std::string froot, proot, session, scope = "faces", approval, reason = "vm_face_lifecycle", confirm;
    int faces = 1000, sessions = 10, dim = 128, seed = 1; bool crops = false, execute = false, force = false;
    double min_ratio = 0.25; uint64_t min_bytes = 4ull << 20; int min_hist = 0, min_ck = 0; std::vector<std::string> holds;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i]; auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--faces-root") froot = next(); else if (a == "--pop-root") proot = next(); else if (a == "--session") session = next(); else if (a == "--scope") scope = next();
        else if (a == "--faces") faces = std::atoi(next().c_str()); else if (a == "--sessions") sessions = std::atoi(next().c_str()); else if (a == "--dim") dim = std::atoi(next().c_str());
        else if (a == "--seed") seed = std::atoi(next().c_str()); else if (a == "--crops") crops = true; else if (a == "--execute") execute = true; else if (a == "--confirm") confirm = next();
        else if (a == "--approval-ref") approval = next(); else if (a == "--reason") reason = next(); else if (a == "--hold") holds.push_back(next()); else if (a == "--force") force = true;
        else if (a == "--min-free-ratio") min_ratio = std::atof(next().c_str()); else if (a == "--min-free-bytes") min_bytes = std::strtoull(next().c_str(), nullptr, 10);
        else if (a == "--min-history-days") min_hist = std::atoi(next().c_str()); else if (a == "--min-checkpoint-days") min_ck = std::atoi(next().c_str());
        else { std::fprintf(stderr, "unknown argument %s\n", a.c_str()); return 2; }
    }
    if (froot.empty()) { std::fprintf(stderr, "--faces-root is required\n"); return 2; }
    FaceIndexConfig fc; fc.root_directory = froot; fc.embedding_retention_hours = 0; fc.crop_retention_hours = 0; fc.max_faces = 0; fc.max_crop_bytes = 0;
    FaceIndex fi(fc); std::string e;
    if (!fi.open(e)) { std::fprintf(stderr, "faces.db: %s\n", e.c_str()); return 1; }

    if (cmd == "make") {
        EmbeddingSpec sp; sp.model_name = "synthetic"; sp.model_version = "1"; sp.model_sha256 = "synthetic"; sp.preprocessing = "synthetic"; sp.dimension = dim; sp.dtype = "f32"; sp.metric = "cosine";
        int64_t model = 0;
        if (!fi.register_model({"synthetic_detector", "1", "synthetic"}, "whole320", {"synthetic", "1", "synthetic"}, "synthetic", sp, true, model, e)) { std::fprintf(stderr, "model: %s\n", e.c_str()); return 1; }
        std::mt19937 rng(static_cast<unsigned>(seed)); std::normal_distribution<float> nd(0.f, 1.f);
        std::vector<uint8_t> crop(3000, 0x55);                                          // a small fake JPEG-sized payload (not an image: the tool never decodes it)
        const int64_t t0 = 1'767'261'600'000LL; const auto start = std::chrono::steady_clock::now();
        for (int i = 1; i <= faces; ++i) {
            ObjSrcFrame f; f.source_type = "display"; f.kind = "history"; f.id = i; f.source_id = "main_display"; f.capture_utc_ms = t0 + i * 1000LL; f.width = 640; f.height = 360; f.image_available = true;
            f.session_id = "sess-" + std::to_string(i % std::max(1, sessions)); f.expected_media_id = "ad-x"; f.reported_media_id = "ad-x"; f.capture_method = "resilience_grpc"; f.provenance = "synthetic";
            f.playback_offset_ms = i * 1000; f.time_uncertainty_ms = 252; f.sha256 = "synthetic";
            FaceToStore s; s.face.x = 100; s.face.y = 50; s.face.w = 60; s.face.h = 60; s.face.score = 0.9f; s.face.has_landmarks = true;
            for (int k = 0; k < 5; ++k) s.face.landmarks[static_cast<size_t>(k)] = {110.f + 10 * k, 70.f + 3 * k};
            s.quality.face_px = 60; s.quality.det_score = 0.9f; s.quality.sharpness = 30.f;
            s.embedding.resize(static_cast<size_t>(dim)); for (auto& x : s.embedding) x = nd(rng);
            if (crops) { s.crop_jpeg = crop; s.crop_width = 112; s.crop_height = 112; }
            FaceFrameProgress p; p.status = "ok"; p.faces_found = 1;
            const auto r = fi.index_frame(f, model, {s}, p);
            if (!r.ok()) { std::fprintf(stderr, "index_frame %d: %s\n", i, r.message.c_str()); return 1; }
        }
        std::printf("{\"made_faces\":%d,\"sessions\":%d,\"dim\":%d,\"seconds\":%.2f,\"db_bytes\":%llu}\n", faces, sessions, dim, ms_since(start) / 1000.0, static_cast<unsigned long long>(fi.summary().db_bytes));
        return 0;
    }

    if (cmd == "stats") {
        uint64_t pages = 0, freep = 0, ps = 0; fi.freelist_stats(pages, freep, ps); const auto s = fi.summary();
        std::printf("{\"faces\":%llu,\"vector_bytes\":%llu,\"db_bytes\":%llu,\"pages\":%llu,\"free_pages\":%llu,\"page_size\":%llu,\"crops\":%llu,\"suppressed_sessions\":%zu}\n", static_cast<unsigned long long>(s.faces),
                    static_cast<unsigned long long>(s.vector_bytes), static_cast<unsigned long long>(s.db_bytes), static_cast<unsigned long long>(pages), static_cast<unsigned long long>(freep),
                    static_cast<unsigned long long>(ps), static_cast<unsigned long long>(s.crops_retained), fi.suppressed_sessions().size());
        return 0;
    }

    if (cmd == "vacuum") {
        uint64_t pages = 0, freep = 0, ps = 0; fi.freelist_stats(pages, freep, ps); const uint64_t before = pages * ps;
        bool did = false; const unsigned long long w0 = io_wchar(); const auto t = std::chrono::steady_clock::now();
        const bool ok = force ? (did = true, fi.vacuum(e)) : fi.maybe_vacuum(min_ratio, min_bytes, did, e);
        const double ms = ms_since(t); fi.freelist_stats(pages, freep, ps);
        std::printf("{\"ok\":%s,\"vacuumed\":%s,\"ms\":%.1f,\"bytes_before\":%llu,\"bytes_after\":%llu,\"bytes_written\":%llu}\n", ok ? "true" : "false", did ? "true" : "false", ms, static_cast<unsigned long long>(before), static_cast<unsigned long long>(pages * ps), io_wchar() - w0);
        return ok ? 0 : 1;
    }

    std::unique_ptr<PopStore> pop;
    if (!proot.empty()) { PopConfig pc; pc.root_directory = proot; pop = std::make_unique<PopStore>(pc); if (!pop->open(e) || !pop->history_open(e)) { std::fprintf(stderr, "pop.db: %s\n", e.c_str()); return 1; } }
    SessionPurger sp(&fi, pop.get(), froot + "/purge");
    EvidencePolicy pol; pol.require_approval_ref = true; pol.history_min_retention_ms = min_hist * 86400000LL; pol.checkpoint_min_retention_ms = min_ck * 86400000LL; for (const auto& h : holds) pol.holds.insert(h);

    if (cmd == "recover") { const int n = sp.recover(pol); std::printf("{\"recovered\":%d,\"pending\":%zu}\n", n, sp.pending_operations().size()); return 0; }

    if (cmd == "purge") {
        if (session.empty()) { std::fprintf(stderr, "--session is required\n"); return 2; }
        SessionPurgeRequest q; q.session_id = session; q.reason = reason; q.approval_ref = approval; q.dry_run = !execute;
        if (!parse_scope(scope, q.scope)) { std::fprintf(stderr, "scope must be faces, faces+history or faces+history+checkpoints\n"); return 2; }
        if (execute && confirm != "purge session") { std::fprintf(stderr, "--execute needs --confirm \"purge session\"\n"); return 2; }
        const unsigned long long w0 = io_wchar(); const auto t = std::chrono::steady_clock::now();
        const SessionPurgeReport r = sp.execute(q, pol); const double ms = ms_since(t); const unsigned long long wrote = io_wchar() - w0;
        const auto& p = r.plan;
        std::printf("{\"state\":\"%s\",\"ok\":%s,\"dry_run\":%s,\"ms\":%.1f,\"op\":\"%s\",\"faces\":%llu,\"progress_rows\":%llu,\"crops\":%llu,\"history_rows\":%llu,\"history_own_images\":%llu,\"checkpoint_images\":%llu,"
                    "\"decisions\":{\"history\":\"%s\",\"checkpoints\":\"%s\"},\"crop_files_unlinked\":%llu,\"pop_files_unlinked\":%llu,\"verified\":%s,\"vacuum_recommended\":%s,\"bytes_written\":%llu,\"deferred\":[",
                    r.state.c_str(), r.ok ? "true" : "false", r.dry_run ? "true" : "false", ms, r.op_id.c_str(), static_cast<unsigned long long>(p.faces.faces), static_cast<unsigned long long>(p.faces.progress_rows),
                    static_cast<unsigned long long>(p.faces.crops_retained), static_cast<unsigned long long>(p.history_rows), static_cast<unsigned long long>(p.history_own_images),
                    static_cast<unsigned long long>(p.checkpoint_images), p.history_decision.code.c_str(), p.checkpoint_decision.code.c_str(), static_cast<unsigned long long>(r.crop_files_unlinked), static_cast<unsigned long long>(r.pop_files_unlinked),
                    r.verification.ok ? "true" : "false", r.vacuum_recommended ? "true" : "false", wrote);
        for (size_t i = 0; i < p.deferred.size(); ++i) std::printf("%s\"%s\"", i ? "," : "", jesc(p.deferred[i]).c_str());
        std::printf("]%s%s}\n", r.error.empty() ? "" : ",\"error\":\"", r.error.empty() ? "" : (jesc(r.error) + "\"").c_str());
        return r.ok ? 0 : 1;
    }
    std::fprintf(stderr, "unknown command %s\n", cmd.c_str());
    return 2;
}
