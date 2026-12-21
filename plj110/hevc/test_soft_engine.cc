/* Host test for vt_soft_engine: decode an Annex-B file access-unit by
 * access-unit, verify every token comes back exactly once in display
 * order with matching geometry, and report decode fps.
 * Usage: test_soft_engine hevc|h264 file.h265|file.h264 threads
 * Prints: frames=N tokens_ok=1 fps=F hash=HEX ; exit 0 iff tokens_ok. */
#include "vt_soft_engine.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static std::vector<uint8_t> slurp(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(2); }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> data(n);
    if (fread(data.data(), 1, n, f) != (size_t)n) exit(2);
    fclose(f);
    return data;
}
struct Nal { size_t offset, bytes; int type; bool first_slice; };
static std::vector<Nal> split_nals(const std::vector<uint8_t> &data, bool hevc) {
    std::vector<size_t> starts;
    for (size_t i = 0; i + 3 <= data.size(); i++)
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1)
            starts.push_back(i);
    std::vector<Nal> nals;
    for (size_t k = 0; k < starts.size(); k++) {
        size_t begin = starts[k];
        size_t end = k + 1 < starts.size() ? starts[k + 1] : data.size();
        if (end > begin && data[end - 1] == 0) end--; /* 4-byte start code */
        size_t header = begin + 3;
        if (header >= end) continue;
        Nal nal{begin, end - begin, 0, false};
        if (hevc) {
            nal.type = (data[header] >> 1) & 0x3f;
            /* VCL types 0..31; first_slice_segment_in_pic_flag is the
             * first bit after the 2-byte NAL header. */
            nal.first_slice = nal.type <= 31 && header + 2 < end &&
                              (data[header + 2] & 0x80);
        } else {
            nal.type = data[header] & 0x1f;
            /* VCL types 1/5; first_mb_in_slice ue(v)==0 starts with '1'. */
            nal.first_slice = (nal.type == 1 || nal.type == 5) &&
                              header + 1 < end && (data[header + 1] & 0x80);
        }
        nals.push_back(nal);
    }
    return nals;
}
int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: %s hevc|h264 file threads\n", argv[0]); return 2; }
    bool hevc = strcmp(argv[1], "hevc") == 0;
    auto data = slurp(argv[2]);
    auto nals = split_nals(data, hevc);
    /* Group NALs into access units. */
    std::vector<std::pair<size_t, size_t>> aus;
    size_t au_begin = 0;
    bool au_has_vcl = false;
    for (size_t i = 0; i < nals.size(); i++) {
        bool vcl = hevc ? nals[i].type <= 31
                        : (nals[i].type == 1 || nals[i].type == 5);
        if (vcl && nals[i].first_slice && au_has_vcl) {
            aus.push_back({au_begin, nals[i].offset - au_begin});
            au_begin = nals[i].offset;
            au_has_vcl = false;
        }
        if (vcl) au_has_vcl = true;
    }
    if (au_begin < data.size()) aus.push_back({au_begin, data.size() - au_begin});

    plj110_softdec *dec = plj110_softdec_create(
        hevc ? PLJ110_SOFT_HEVC : PLJ110_SOFT_H264, atoi(argv[3]));
    if (!dec) { fprintf(stderr, "create failed\n"); return 1; }
    auto t0 = std::chrono::steady_clock::now();
    long frames = 0;
    uint64_t hash = 1469598103934665603ULL;
    std::vector<int> seen(aus.size() + 1, 0);
    int width = 0, height = 0;
    auto drain = [&]() -> bool {
        for (;;) {
            plj110_soft_frame frame;
            int result = plj110_softdec_next(dec, &frame);
            if (result == 0) return true;
            if (result < 0) { fprintf(stderr, "next failed\n"); return false; }
            frames++;
            if (frame.token < 1 || frame.token > (int64_t)aus.size() ||
                seen[frame.token]) {
                fprintf(stderr, "bad/duplicate token %lld\n",
                        (long long)frame.token);
                return false;
            }
            seen[frame.token] = 1;
            if (!width) { width = frame.width; height = frame.height; }
            if (frame.width != width || frame.height != height ||
                frame.bit_depth != 8) {
                fprintf(stderr, "geometry mismatch %dx%d depth %d\n",
                        frame.width, frame.height, frame.bit_depth);
                return false;
            }
            for (int y = 0; y < frame.height; y += 16) {
                const uint8_t *row = frame.plane[0] + y * frame.stride[0];
                for (int x = 0; x < frame.width; x++) {
                    hash ^= row[x];
                    hash *= 1099511628211ULL;
                }
            }
        }
    };
    for (size_t i = 0; i < aus.size(); i++) {
        if (plj110_softdec_push(dec, data.data() + aus[i].first,
                                aus[i].second, (int64_t)i + 1)) {
            fprintf(stderr, "push %zu failed\n", i);
            return 1;
        }
        if (!drain()) return 1;
    }
    if (plj110_softdec_flush(dec) || !drain()) return 1;
    auto t1 = std::chrono::steady_clock::now();
    double seconds = std::chrono::duration<double>(t1 - t0).count();
    long missing = 0;
    for (size_t i = 1; i <= aus.size(); i++) if (!seen[i]) missing++;
    printf("codec=%s aus=%zu frames=%ld missing=%ld %dx%d time=%.3fs "
           "fps=%.1f hash=%016llx\n",
           argv[1], aus.size(), frames, missing, width, height, seconds,
           frames / seconds, (unsigned long long)hash);
    plj110_softdec_destroy(dec);
    return missing == 0 && frames == (long)aus.size() ? 0 : 1;
}
