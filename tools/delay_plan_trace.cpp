// Diagnostic translation unit only. The audio path writes to a bounded buffer.
// The internal host releases the controller after its paced render has ended.
#define lex480_hsp_prepare lex480_trace_prepare
#define lex480_hsp_render lex480_trace_render
#define lex480_hsp_destroy lex480_trace_destroy
#include "../native/live_controller.cpp"
#undef lex480_hsp_prepare
#undef lex480_hsp_render
#undef lex480_hsp_destroy

#include <cstdlib>
#include <fstream>

extern "C" bool lex480_hsp_prepare(Lex480Hsp*, const std::uint8_t*, const std::uint8_t*,
    const std::uint8_t*, const std::uint8_t*, const std::uint8_t*, const std::uint8_t*, HspDecodeError*);
extern "C" bool lex480_hsp_render(Lex480Hsp*, const std::uint32_t*, std::int32_t*, std::uint32_t, HspRenderError*);
extern "C" void lex480_hsp_destroy(Lex480Hsp*);

namespace {
constexpr unsigned duration = 4096;
struct PrepareCall {
    std::uint32_t frame;
    std::uint32_t repeats;
    std::array<std::array<std::uint8_t, 480>, 6> images;
};
static_assert(sizeof(PrepareCall) == 2888);
std::array<PrepareCall, duration+1> calls;
Lex480Hsp* observed = nullptr;
unsigned frames = 0, count = 0;
}

extern "C" bool lex480_trace_prepare(Lex480Hsp* board, const std::uint8_t* p0, const std::uint8_t* p1,
        const std::uint8_t* c0, const std::uint8_t* c1, const std::uint8_t* n0, const std::uint8_t* n1,
        HspDecodeError* error) {
    if (!observed) observed = board;
    const bool ok = lex480_hsp_prepare(board,p0,p1,c0,c1,n0,n1,error);
    if (board == observed && frames < duration) {
        if (count == calls.size()) std::abort();
        auto& call = calls[count++];
        call.frame = frames;
        call.repeats = ok && lex480_hsp_plan_repeats(board);
        const std::array pages{p0,p1,c0,c1,n0,n1};
        for (unsigned i = 0; i < pages.size(); ++i)
            std::copy_n(pages[i],call.images[i].size(),call.images[i].begin());
    }
    return ok;
}

extern "C" bool lex480_trace_render(Lex480Hsp* board, const std::uint32_t* input, std::int32_t* output,
                                    std::uint32_t n, HspRenderError* error) {
    const bool ok = lex480_hsp_render(board,input,output,n,error);
    if (board == observed && ok) frames += n;
    return ok;
}

extern "C" void lex480_trace_destroy(Lex480Hsp* board) {
    if (board && board == observed) {
        if (frames >= duration) {
            const char* path = std::getenv("LEX480_PLAN_TRACE");
            if (!path || !std::ofstream(path,std::ios::binary).write(reinterpret_cast<const char*>(calls.data()),
                                                                     sizeof(PrepareCall)*count)) std::abort();
        }
        observed = nullptr;
        frames = count = 0;
    }
    lex480_hsp_destroy(board);
}
