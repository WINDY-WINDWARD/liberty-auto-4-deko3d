// Copyright 2026 Liberty Auto 4 - deko3d contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//
// gta4-lsfg-prep: build LSFG-Deko3D shader caches from a user-supplied
// Lossless.dll (SPIR-V from 3.2.2 and older, or DXBC from 3.3 and newer).
//
// The cache format and shader graph match overlay/thirdparty/lsfg-deko3d and
// the deko3d bridge in overlay/glue/rexglue-sdk-main/src/ui/deko3d.
#include <lsfg/common/cache_store.hpp>
#include <lsfg/common/prepare.hpp>

#include <pthread.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace {

struct Job {
  std::string dll_path;
  std::string out_root;
  std::uint32_t flow_denominator = 4;
  int status = 1;
};

bool read_file(const std::string& path, std::vector<std::uint8_t>& out) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  in.seekg(0, std::ios::end);
  const std::streamoff size = in.tellg();
  if (size <= 0) return false;
  in.seekg(0, std::ios::beg);
  out.resize(static_cast<std::size_t>(size));
  in.read(reinterpret_cast<char*>(out.data()), size);
  return in.good();
}

void run_variant(const std::vector<std::uint8_t>& dll, const std::string& out_root,
                 const char* name, bool performance, std::uint32_t flow_denominator,
                 bool& ok) {
  lsfg::prepare::Options opts;
  opts.precision = lsfg::shaders::Precision::high;
  opts.graph.performance = performance;
  opts.graph.hdr = false;
  opts.graph.generated_frames = 1;
  opts.graph.flow_numerator = 1;
  opts.graph.flow_denominator = flow_denominator;
  opts.translation.glsl_version = 450;
  opts.translation.unformatted_storage_image_format = lsfg::spirv::ImageFormat::rgba8;
  opts.keep_glsl = false;

  lsfg::prepare::Result result;
  const lsfg::ErrorCode rc = lsfg::prepare::run(
      dll, opts, result,
      [name](const lsfg::prepare::ModuleReport& rep) {
        std::printf("[%s] %s id=%u glsl=%zuB dksh=%zuB regs=%u\n", name, rep.name.c_str(),
                    rep.resource_id, rep.glsl_bytes, rep.dksh_bytes, rep.registers);
        std::fflush(stdout);
      });
  if (!lsfg::succeeded(rc)) {
    std::fprintf(stderr, "error: prepare %s failed: %s\n", name,
                 std::string(lsfg::error_name(rc)).c_str());
    ok = false;
    return;
  }

  const std::string dir = out_root + "/" + name;
  const lsfg::ErrorCode wrc = lsfg::cache::write(dir, result.contents);
  if (!lsfg::succeeded(wrc)) {
    std::fprintf(stderr, "error: writing %s failed: %s\n", dir.c_str(),
                 std::string(lsfg::error_name(wrc)).c_str());
    ok = false;
    return;
  }
  std::printf("[%s] wrote %zu shaders to %s\n", name, result.contents.passes.size(), dir.c_str());
  std::fflush(stdout);
}

void* worker(void* arg) {
  auto* job = static_cast<Job*>(arg);
  std::vector<std::uint8_t> dll;
  if (!read_file(job->dll_path, dll)) {
    std::fprintf(stderr, "error: cannot read %s\n", job->dll_path.c_str());
    return nullptr;
  }
  if (dll.size() < 1024 || dll[0] != 'M' || dll[1] != 'Z') {
    std::fprintf(stderr, "error: %s is not a Windows DLL\n", job->dll_path.c_str());
    return nullptr;
  }

  bool ok = true;
  run_variant(dll, job->out_root, "Performance", true, job->flow_denominator, ok);
  if (ok) {
    run_variant(dll, job->out_root, "Quality", false, job->flow_denominator, ok);
  }
  job->status = ok ? 0 : 1;
  return nullptr;
}

void usage(const char* argv0) {
  std::fprintf(stderr,
               "usage: %s <Lossless.dll> <output-dir> [flow]\n"
               "  output-dir: folder that will contain Performance/ and Quality/ caches\n"
               "              (copy it to sdmc:/config/lsfg/Cache/Deko3D)\n"
               "  flow:       1, 2, 3 or 4 (default 4, quarter flow; matches config default)\n",
               argv0);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 3 && argc != 4) {
    usage(argv[0]);
    return 2;
  }
  Job job;
  job.dll_path = argv[1];
  job.out_root = argv[2];
  if (argc == 4) {
    const int flow = std::atoi(argv[3]);
    if (flow < 1 || flow > 4) {
      usage(argv[0]);
      return 2;
    }
    job.flow_denominator = flow >= 3 ? 4u : (flow >= 2 ? 2u : 1u);
  }
  while (!job.out_root.empty() && (job.out_root.back() == '/' || job.out_root.back() == '\\')) {
    job.out_root.pop_back();
  }
  if (job.out_root.empty()) {
    usage(argv[0]);
    return 2;
  }

  // uam's GLSL frontend and nv50_ir recurse deeply. Run on a dedicated thread
  // with a 16 MB stack, as on the console.
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 16u * 1024u * 1024u);
  pthread_t thread{};
  const int rc = pthread_create(&thread, &attr, worker, &job);
  pthread_attr_destroy(&attr);
  if (rc != 0) {
    std::fprintf(stderr, "error: cannot start compiler thread\n");
    return 1;
  }
  pthread_join(thread, nullptr);
  return job.status;
}
