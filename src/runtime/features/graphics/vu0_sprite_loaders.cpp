// VU0 sprite macro-mode loaders + VU0 data-memory seed feature.
// See vu0_sprite_loaders.h for the guest functions, memory layout and environment switches.

#include "vu0_sprite_loaders.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/tol_env.h"

#include <cstdio>
#include <cstring>

namespace tol::features::vu0SpriteLoaders
{
    namespace
    {
        constexpr uint32_t kVU0DataBytes = 4096u; // 0x11004000 .. 0x11004FFF
        constexpr uint32_t kVU0SeedBytes = 4096u;

        // VU0 data memory is 256 qwords; the qword index in a VI register wraps at 8 bits.
        uint32_t vu0DataByteOffset(uint32_t index)
        {
            return (index & 0xFFu) * 16u;
        }

        __m128 vu0LoadQword(const uint8_t *mem, uint32_t index)
        {
            __m128 value;
            std::memcpy(&value, mem + vu0DataByteOffset(index), 16u);
            return value;
        }

        void vu0StoreQword(uint8_t *mem, uint32_t index, const __m128 &value)
        {
            std::memcpy(mem + vu0DataByteOffset(index), &value, 16u);
        }

        void vu0LoadBlock4(const uint8_t *mem, uint32_t base, __m128 out[4])
        {
            for (uint32_t i = 0u; i < 4u; ++i)
                out[i] = vu0LoadQword(mem, base + i);
        }

        void vu0StoreBlock4(uint8_t *mem, uint32_t base, const __m128 in[4])
        {
            for (uint32_t i = 0u; i < 4u; ++i)
                vu0StoreQword(mem, base + i, in[i]);
        }

        // One column of the macro-mode matrix product emitted by the sprite helpers:
        //   out = a0 * broadcast(b.x) + a1 * broadcast(b.y)
        //       + a2 * broadcast(b.z) + a3 * broadcast(b.w)
        // which is the `vmulax / vmadday / vmaddaz / vmaddw` sequence in the guest code.
        __m128 vu0ComposeColumn(const __m128 a[4], const __m128 &b)
        {
            __m128 acc = _mm_mul_ps(a[0], _mm_shuffle_ps(b, b, _MM_SHUFFLE(0, 0, 0, 0)));
            acc = _mm_add_ps(acc, _mm_mul_ps(a[1], _mm_shuffle_ps(b, b, _MM_SHUFFLE(1, 1, 1, 1))));
            acc = _mm_add_ps(acc, _mm_mul_ps(a[2], _mm_shuffle_ps(b, b, _MM_SHUFFLE(2, 2, 2, 2))));
            return _mm_add_ps(acc, _mm_mul_ps(a[3], _mm_shuffle_ps(b, b, _MM_SHUFFLE(3, 3, 3, 3))));
        }

        void vu0Compose4(const __m128 a[4], const __m128 b[4], __m128 out[4])
        {
            for (uint32_t j = 0u; j < 4u; ++j)
                out[j] = vu0ComposeColumn(a, b[j]);
        }

        // All sprite-path overrides plus the optional data-memory seed. State is limited to the
        // one-shot trace latch; every override reads/writes VU0 data memory through the runtime.
        class Vu0SpriteLoadersFeature
        {
        public:
            static Vu0SpriteLoadersFeature &instance()
            {
                static Vu0SpriteLoadersFeature feature;
                return feature;
            }

            void install(PS2Runtime &runtime)
            {
                installLoaders(runtime);
                loadSeed(runtime);
            }

        private:
            bool traceDumped_ = false;

            void traceVU0MemoryOnce(const uint8_t *mem)
            {
                if (!tol::env::present("TOL_TRACE_VU0MEM") || traceDumped_)
                    return;
                traceDumped_ = true;
                std::fprintf(stderr, "[vu0mem] first 12 qwords of VU0 data memory:");
                for (uint32_t q = 0u; q < 12u; ++q)
                {
                    uint64_t lo = 0u, hi = 0u;
                    std::memcpy(&lo, mem + q * 16u, 8u);
                    std::memcpy(&hi, mem + q * 16u + 8u, 8u);
                    std::fprintf(stderr, " [%02u]=%016llX%016LLX", q, static_cast<unsigned long long>(hi),
                                 static_cast<unsigned long long>(lo));
                }
                std::fprintf(stderr, "\n");
            }

            // ---- VU0 macro register loaders ----------------------------------------------------
            // The guest keeps four loader entry points in one code block: 0x15CB70, 0x15CBB0,
            // 0x15CC00 and 0x15CC50. Each is a run of `vlqi.xyzw vfN, ($viK++)` that loads the
            // sprite transform matrix/vectors from VU0 data memory into VU0 registers.
            void spriteVu0Load(uint8_t * /*rdram*/, R5900Context *ctx, PS2Runtime *runtime)
            {
                const uint8_t *mem = runtime->memory().getVU0Data();
                if (mem == nullptr)
                {
                    ctx->pc = GPR_U32(ctx, 31);
                    return;
                }

                const uint32_t entry = ctx->pc;
                if (entry == 0x0015CBB0u)
                {
                    for (uint32_t i = 0u; i < 15u; ++i)
                        ctx->vu0_vf[1u + i] = vu0LoadQword(mem, i);
                    ctx->vi[1] = 15u;
                }
                else if (entry == 0x0015CC00u)
                {
                    for (uint32_t i = 0u; i < 11u; ++i)
                        ctx->vu0_vf[1u + i] = vu0LoadQword(mem, i);
                    for (uint32_t i = 0u; i < 4u; ++i)
                        ctx->vu0_vf[16u + i] = vu0LoadQword(mem, 15u + i);
                    ctx->vi[1] = 11u;
                    ctx->vi[2] = 19u;
                }
                else if (entry == 0x0015CC50u)
                {
                    for (uint32_t i = 0u; i < 19u; ++i)
                        ctx->vu0_vf[1u + i] = vu0LoadQword(mem, i);
                    ctx->vi[1] = 19u;
                }
                else // 0x0015CB70
                {
                    for (uint32_t i = 0u; i < 11u; ++i)
                        ctx->vu0_vf[1u + i] = vu0LoadQword(mem, i);
                    ctx->vi[1] = 11u;
                }
                traceVU0MemoryOnce(mem);
                ctx->pc = GPR_U32(ctx, 31);
            }

            // ---- VU0 data-memory accessors ------------------------------------------------------
            // 0x15C740 / 0x15C760: copy one qword between EE memory (a2) and VU0 data memory
            // (qword index a1). The recompiled corpus emits these `vlqi`/`vsqi` opcodes as
            // READ128/WRITE128 at (vi & 0x3FF) << 4, i.e. an EE address, but the hardware address
            // is VU0 data memory (0x11004000 = PS2Memory::getVU0Data()).
            void spriteVu0WriteIndexed(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                uint8_t *mem = runtime->memory().getVU0Data();
                const uint32_t index = GPR_U32(ctx, 5) & 0xFFFFu;
                const uint32_t source = GPR_U32(ctx, 6);
                if (mem != nullptr)
                {
                    const __m128i value = runtime->Load128(rdram, ctx, source);
                    std::memcpy(mem + vu0DataByteOffset(index), &value, 16u);
                    ctx->vi[1] = static_cast<uint16_t>(index + 1u);
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            void spriteVu0ReadIndexed(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                const uint8_t *mem = runtime->memory().getVU0Data();
                const uint32_t index = GPR_U32(ctx, 5) & 0xFFFFu;
                const uint32_t destination = GPR_U32(ctx, 6);
                if (mem != nullptr)
                {
                    __m128i value{};
                    std::memcpy(&value, mem + vu0DataByteOffset(index), 16u);
                    runtime->Store128(rdram, ctx, destination, value);
                    ctx->vi[1] = static_cast<uint16_t>(index + 1u);
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            // 0x15C780 / 0x15C7B0: copy four qwords between EE memory (a2) and VU0 data memory
            // starting at qword index a1.
            void spriteVu0WriteBlock4(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                uint8_t *mem = runtime->memory().getVU0Data();
                const uint32_t index = GPR_U32(ctx, 5) & 0xFFFFu;
                const uint32_t src = GPR_U32(ctx, 6);
                if (mem != nullptr)
                {
                    for (uint32_t i = 0u; i < 4u; ++i)
                    {
                        const __m128i value = runtime->Load128(rdram, ctx, src + i * 16u);
                        std::memcpy(mem + vu0DataByteOffset(index + i), &value, 16u);
                    }
                    ctx->vi[1] = static_cast<uint16_t>(index + 4u);
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            void spriteVu0ReadBlock4(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                const uint8_t *mem = runtime->memory().getVU0Data();
                const uint32_t index = GPR_U32(ctx, 5) & 0xFFFFu;
                const uint32_t dst = GPR_U32(ctx, 6);
                if (mem != nullptr)
                {
                    for (uint32_t i = 0u; i < 4u; ++i)
                    {
                        __m128i value{};
                        std::memcpy(&value, mem + vu0DataByteOffset(index + i), 16u);
                        runtime->Store128(rdram, ctx, dst + i * 16u, value);
                    }
                    ctx->vi[1] = static_cast<uint16_t>(index + 4u);
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            // ---- VU0 matrix helpers -------------------------------------------------------------
            // 0x15BF60: read 4 matrix rows from EE memory (a1), stage them at q31..q34, multiply
            // the pending clip vectors at q27..q30 by that matrix and store the result at q0..q3.
            void spriteVu0Matrix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                uint8_t *mem = runtime->memory().getVU0Data();
                if (mem == nullptr)
                {
                    ctx->pc = GPR_U32(ctx, 31);
                    return;
                }
                const uint32_t matrixAddress = GPR_U32(ctx, 5);
                __m128 matrix[4];
                for (uint32_t i = 0u; i < 4u; ++i)
                    matrix[i] = _mm_castsi128_ps(runtime->Load128(rdram, ctx, matrixAddress + i * 16u));

                __m128 pending[4];
                vu0LoadBlock4(mem, 0x1Bu, pending);
                vu0StoreBlock4(mem, 0x1Fu, matrix);

                __m128 out[4];
                vu0Compose4(pending, matrix, out);
                vu0StoreBlock4(mem, 0x00u, out);

                ctx->vi[1] = 0x23u;
                ctx->vi[2] = 4u;
                ctx->pc = GPR_U32(ctx, 31);
            }

            // 0x15BEE0: q27..q30 = q19..q22 * q23..q26.
            void spriteVu0MatrixBEE0(uint8_t * /*rdram*/, R5900Context *ctx, PS2Runtime *runtime)
            {
                uint8_t *mem = runtime->memory().getVU0Data();
                if (mem != nullptr)
                {
                    __m128 a[4], b[4], out[4];
                    vu0LoadBlock4(mem, 0x13u, a);
                    vu0LoadBlock4(mem, 0x17u, b);
                    vu0Compose4(a, b, out);
                    vu0StoreBlock4(mem, 0x1Bu, out);
                    ctx->vi[1] = 0x1Fu;
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            // 0x15BFF0: stage q43..q46 at q31..q34, multiply pending q27..q30 by that matrix and
            // store the result at q0..q3.
            void spriteVu0MatrixBFF0(uint8_t * /*rdram*/, R5900Context *ctx, PS2Runtime *runtime)
            {
                uint8_t *mem = runtime->memory().getVU0Data();
                if (mem != nullptr)
                {
                    __m128 matrix[4], pending[4], out[4];
                    vu0LoadBlock4(mem, 0x2Bu, matrix);
                    vu0StoreBlock4(mem, 0x1Fu, matrix);
                    vu0LoadBlock4(mem, 0x1Bu, pending);
                    vu0Compose4(pending, matrix, out);
                    vu0StoreBlock4(mem, 0x00u, out);
                    ctx->vi[1] = 0x2Fu;
                    ctx->vi[2] = 0x23u;
                    ctx->vi[3] = 4u;
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            // 0x15C830: q11..q14 = q35..q38 * q31..q34.
            void spriteVu0MatrixC830(uint8_t * /*rdram*/, R5900Context *ctx, PS2Runtime *runtime)
            {
                uint8_t *mem = runtime->memory().getVU0Data();
                if (mem != nullptr)
                {
                    __m128 a[4], b[4], out[4];
                    vu0LoadBlock4(mem, 0x23u, a);
                    vu0LoadBlock4(mem, 0x1Fu, b);
                    vu0Compose4(a, b, out);
                    vu0StoreBlock4(mem, 0x0Bu, out);
                    ctx->vi[1] = 0x23u;
                    ctx->vi[2] = 0x27u;
                    ctx->vi[3] = 0x0Fu;
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            // 0x15C8C0: q11..q14 = q35..q38 * (q23..q26 * q31..q34).
            void spriteVu0MatrixC8C0(uint8_t * /*rdram*/, R5900Context *ctx, PS2Runtime *runtime)
            {
                uint8_t *mem = runtime->memory().getVU0Data();
                if (mem != nullptr)
                {
                    __m128 pending[4], b[4], temp[4], a[4], out[4];
                    vu0LoadBlock4(mem, 0x17u, pending);
                    vu0LoadBlock4(mem, 0x1Fu, b);
                    vu0Compose4(pending, b, temp);
                    vu0LoadBlock4(mem, 0x23u, a);
                    vu0Compose4(a, temp, out);
                    vu0StoreBlock4(mem, 0x0Bu, out);
                    ctx->vi[1] = 0x23u;
                    ctx->vi[2] = 0x1Bu;
                    ctx->vi[3] = 0x27u;
                    ctx->vi[4] = 0x0Fu;
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            // 0x15C9B0: copy q39..q42 to q15..q18.
            void spriteVu0VectorCopyC9B0(uint8_t * /*rdram*/, R5900Context *ctx, PS2Runtime *runtime)
            {
                uint8_t *mem = runtime->memory().getVU0Data();
                if (mem != nullptr)
                {
                    __m128 v[4];
                    vu0LoadBlock4(mem, 0x27u, v);
                    vu0StoreBlock4(mem, 0x0Fu, v);
                    ctx->vi[1] = 0x2Bu;
                    ctx->vi[2] = 0x13u;
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            // 0x15C9F0: q15..q18 = q39..q42 * q31..q34, with the fourth column multiplied by $vf0.
            void spriteVu0MatrixC9F0(uint8_t * /*rdram*/, R5900Context *ctx, PS2Runtime *runtime)
            {
                uint8_t *mem = runtime->memory().getVU0Data();
                if (mem != nullptr)
                {
                    __m128 a[4], b[4], out[4];
                    vu0LoadBlock4(mem, 0x27u, a);
                    vu0LoadBlock4(mem, 0x1Fu, b);
                    vu0Compose4(a, b, out);
                    out[3] = _mm_setzero_ps();
                    vu0StoreBlock4(mem, 0x0Fu, out);
                    ctx->vi[1] = 0x23u;
                    ctx->vi[2] = 0x2Bu;
                    ctx->vi[3] = 0x13u;
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            // 0x15CA80: q15..q18 = q39..q42 * (q23..q26 * q31..q34), fourth column with $vf0.
            void spriteVu0MatrixCA80(uint8_t * /*rdram*/, R5900Context *ctx, PS2Runtime *runtime)
            {
                uint8_t *mem = runtime->memory().getVU0Data();
                if (mem != nullptr)
                {
                    __m128 pending[4], b[4], temp[4], a[4], out[4];
                    vu0LoadBlock4(mem, 0x17u, pending);
                    vu0LoadBlock4(mem, 0x1Fu, b);
                    vu0Compose4(pending, b, temp);
                    vu0LoadBlock4(mem, 0x27u, a);
                    vu0Compose4(a, temp, out);
                    out[3] = _mm_setzero_ps();
                    vu0StoreBlock4(mem, 0x0Fu, out);
                    ctx->vi[1] = 0x23u;
                    ctx->vi[2] = 0x1Bu;
                    ctx->vi[3] = 0x2Bu;
                    ctx->vi[4] = 0x13u;
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            // 0x15C7F0: copy q35..q38 to q11..q14.
            void spriteVu0MoveBlock4(uint8_t * /*rdram*/, R5900Context *ctx, PS2Runtime *runtime)
            {
                uint8_t *mem = runtime->memory().getVU0Data();
                if (mem != nullptr)
                {
                    __m128 v[4];
                    vu0LoadBlock4(mem, 0x23u, v);
                    vu0StoreBlock4(mem, 0x0Bu, v);
                    ctx->vi[1] = 0x27u;
                    ctx->vi[2] = 0x0Fu;
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            // 0x15C090: q9.xy = f12,f13; q10.xy = f14,f15 (viewport thresholds).
            void spriteVu0SetViewport(uint8_t * /*rdram*/, R5900Context *ctx, PS2Runtime *runtime)
            {
                uint8_t *mem = runtime->memory().getVU0Data();
                if (mem != nullptr)
                {
                    const uint32_t f12 = [&] { uint32_t b = 0u; std::memcpy(&b, &ctx->f[12], 4u); return b; }();
                    const uint32_t f13 = [&] { uint32_t b = 0u; std::memcpy(&b, &ctx->f[13], 4u); return b; }();
                    const uint32_t f14 = [&] { uint32_t b = 0u; std::memcpy(&b, &ctx->f[14], 4u); return b; }();
                    const uint32_t f15 = [&] { uint32_t b = 0u; std::memcpy(&b, &ctx->f[15], 4u); return b; }();
                    const uint32_t o9 = vu0DataByteOffset(9u);
                    const uint32_t o10 = vu0DataByteOffset(10u);
                    std::memcpy(mem + o9 + 0u, &f12, 4u);
                    std::memcpy(mem + o9 + 4u, &f13, 4u);
                    std::memcpy(mem + o10 + 0u, &f14, 4u);
                    std::memcpy(mem + o10 + 4u, &f15, 4u);
                    ctx->vi[1] = 11u;
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            // 0x15C6E0 / 0x15C700 / 0x15C720: store one float component (x/y/z) into qword index a1.
            void spriteVu0SetLane(uint8_t * /*rdram*/, R5900Context *ctx, PS2Runtime *runtime, uint32_t lane)
            {
                uint8_t *mem = runtime->memory().getVU0Data();
                const uint32_t index = GPR_U32(ctx, 5) & 0xFFFFu;
                if (mem != nullptr)
                {
                    uint32_t bits = 0u;
                    std::memcpy(&bits, &ctx->f[12], 4u);
                    std::memcpy(mem + vu0DataByteOffset(index) + lane * 4u, &bits, 4u);
                    ctx->vi[1] = static_cast<uint16_t>(index + 1u);
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            // 0x104510 / 0x104550: generic one-qword VU0 data write/read. Both preserve $vi1/$vf1
            // by saving and restoring them around the `vsqi`/`vlqi` temporary.
            void spriteVu0WriteOneQword(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                uint8_t *mem = runtime->memory().getVU0Data();
                const uint32_t index = GPR_U32(ctx, 4) & 0xFFFFu;
                const uint32_t src = GPR_U32(ctx, 5);
                if (mem != nullptr)
                {
                    const __m128i value = runtime->Load128(rdram, ctx, src);
                    std::memcpy(mem + vu0DataByteOffset(index), &value, 16u);
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            void spriteVu0ReadOneQword(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                const uint8_t *mem = runtime->memory().getVU0Data();
                const uint32_t dst = GPR_U32(ctx, 4);
                const uint32_t index = GPR_U32(ctx, 5) & 0xFFFFu;
                if (mem != nullptr)
                {
                    __m128i value{};
                    std::memcpy(&value, mem + vu0DataByteOffset(index), 16u);
                    runtime->Store128(rdram, ctx, dst, value);
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            void installLoaders(PS2Runtime &runtime)
            {
                struct Entry
                {
                    uint32_t pc;
                    PS2Runtime::RecompiledFunction replacement;
                };
                const Entry entries[] = {
                    {0x0015CB70u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0Load(r, c, rt);
                     }},
                    {0x0015CBB0u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0Load(r, c, rt);
                     }},
                    {0x0015CC00u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0Load(r, c, rt);
                     }},
                    {0x0015CC50u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0Load(r, c, rt);
                     }},
                    {0x0015C740u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0WriteIndexed(r, c, rt);
                     }},
                    {0x0015C760u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0ReadIndexed(r, c, rt);
                     }},
                    {0x0015BF60u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0Matrix(r, c, rt);
                     }},
                    {0x0015C780u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0WriteBlock4(r, c, rt);
                     }},
                    {0x0015C7B0u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0ReadBlock4(r, c, rt);
                     }},
                    {0x0015BEE0u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0MatrixBEE0(r, c, rt);
                     }},
                    {0x0015C090u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0SetViewport(r, c, rt);
                     }},
                    {0x0015BFF0u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0MatrixBFF0(r, c, rt);
                     }},
                    {0x0015C6E0u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0SetLane(r, c, rt, 0u);
                     }},
                    {0x0015C700u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0SetLane(r, c, rt, 1u);
                     }},
                    {0x0015C720u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0SetLane(r, c, rt, 2u);
                     }},
                    {0x0015C7F0u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0MoveBlock4(r, c, rt);
                     }},
                    {0x0015C830u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0MatrixC830(r, c, rt);
                     }},
                    {0x0015C8C0u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0MatrixC8C0(r, c, rt);
                     }},
                    {0x0015C9B0u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0VectorCopyC9B0(r, c, rt);
                     }},
                    {0x0015C9F0u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0MatrixC9F0(r, c, rt);
                     }},
                    {0x0015CA80u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0MatrixCA80(r, c, rt);
                     }},
                    {0x00104510u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0WriteOneQword(r, c, rt);
                     }},
                    {0x00104550u, [](uint8_t *r, R5900Context *c, PS2Runtime *rt) {
                         instance().spriteVu0ReadOneQword(r, c, rt);
                     }},
                };

                const char *local = tol::env::cstr("TOL_VU0_LOCAL");
                const bool disabled = local != nullptr && local[0] == '0' && local[1] == '\0';

                for (const Entry &entry : entries)
                {
                    if (entry.pc == 0x0015CB70u)
                    {
                        // The 0x15CB70 loader stays installed even in the TOL_VU0_LOCAL=0 A/B mode.
                        if (runtime.lookupFunction(entry.pc) != nullptr)
                            runtime.replaceFunction(entry.pc, entry.replacement);
                        continue;
                    }
                    if (disabled)
                        continue;
                    if (runtime.lookupFunction(entry.pc) != nullptr)
                        runtime.replaceFunction(entry.pc, entry.replacement);
                    else
                        std::fprintf(stderr, "[vu0local] 0x%08X missing from the function table\n", entry.pc);
                }
                std::fprintf(stderr, "[vu0local] VU0 data-memory overrides installed\n");
            }

            // Hardware/BIOS-provided VU0 data memory. The sprite transform at 0x15CCBC takes its matrix and
            // scale vectors from VU0 data memory (loaded by the 0x15CB70 family with `vlqi`), and nothing
            // in the game's EE code writes that memory directly. The reference image is therefore captured
            // from PCSX2 at the logo-card flush and loaded here. Kept as a file so no game data lives in
            // the source tree.
            void loadSeed(PS2Runtime &runtime)
            {
                const char *seedPath = tol::env::cstr("TOL_VU0_SEED");
                if (seedPath == nullptr)
                    return;
                std::FILE *fp = std::fopen(seedPath, "rb");
                if (fp == nullptr)
                {
                    std::fprintf(stderr, "[vu0seed] cannot open %s\n", seedPath);
                    return;
                }
                uint8_t *dst = runtime.memory().getVU0Data();
                const size_t got = std::fread(dst, 1u, kVU0SeedBytes, fp);
                std::fclose(fp);
                std::fprintf(stderr, "[vu0seed] loaded %zu bytes from %s\n", got, seedPath);
            }
        };
    } // namespace

    void install(PS2Runtime &runtime)
    {
        Vu0SpriteLoadersFeature::instance().install(runtime);
    }
} // namespace tol::features::vu0SpriteLoaders
