#pragma once

#include <cstdint>

struct Lex480Hsp;

struct HspRenderError {
    std::uint32_t frame;
    std::uint32_t slot;
    std::uint32_t slave;
    std::uint32_t reason;
};

struct HspDecodeError {
    std::uint32_t slot = 0;
    std::uint32_t slave = 0;
    std::uint32_t phase = 0;
    std::uint32_t address = 0;
    std::uint32_t undefinedMask = 0;
    std::uint32_t reason = 0;
};

extern "C" {
Lex480Hsp* lex480_hsp_create();
void lex480_hsp_destroy(Lex480Hsp*);
void lex480_hsp_hold_wide_operand(Lex480Hsp*) noexcept;
#ifdef LEX480_SMOOTH_PARAMETER_STEPS
void lex480_hsp_control_frame(Lex480Hsp*, std::uint64_t frame, bool coefficients) noexcept;
#endif
void lex480_hsp_clear_audio(Lex480Hsp*) noexcept;
#ifdef LEX480_SMOOTH_DELAY_ADDRESSES
void lex480_hsp_expect_delay_address(Lex480Hsp*, unsigned slave, unsigned offsetWord, std::uint16_t wcsAddress,
                               bool smooth) noexcept;
#endif
#ifdef LEX480_HALL_SIZE_CONTROL
void lex480_hsp_discard_sweep_input(Lex480Hsp*, unsigned slave) noexcept;
#endif
void lex480_hsp_set_proms(Lex480Hsp*, const std::uint8_t*, const std::uint8_t*,
                         const std::uint16_t* rows, const std::uint16_t* candidates, bool extend);
void lex480_hsp_prom_usage(const Lex480Hsp*, std::uint16_t* rows, std::uint8_t* used);
void lex480_hsp_carry_prom_state(Lex480Hsp*);
bool lex480_hsp_plan_repeats(const Lex480Hsp*);
bool lex480_hsp_prepare(Lex480Hsp*, const std::uint8_t* prev0, const std::uint8_t* prev1,
                       const std::uint8_t* page0, const std::uint8_t* page1,
                       const std::uint8_t* next0, const std::uint8_t* next1, HspDecodeError*);
bool lex480_hsp_render(Lex480Hsp*, const std::uint32_t*, std::int32_t*, std::uint32_t, HspRenderError*);
bool lex480_hsp_begin_feedback(Lex480Hsp*, const std::uint8_t*, const std::uint8_t*, HspDecodeError*);
bool lex480_hsp_feedback_word(Lex480Hsp*, const std::uint64_t*, unsigned, const std::uint32_t*,
                              std::uint32_t xregIn, std::int32_t*, std::int32_t*, HspDecodeError*, HspRenderError*);
#ifdef LEX480_HALL_PAGE_SEAM
void lex480_hsp_probe_page_edges(Lex480Hsp*, unsigned mask);
#endif
int lex480_hsp_dab_read(const Lex480Hsp*, unsigned);
}
