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

        // VU0 data memory is 256 qwords; hardware wraps the index at 8 bits.
        uint32_t vu0DataByteOffset(uint32_t index)
        {
            return (index & 0xFFu) * 16u;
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

            // ---- Sprite VU0 macro register loader (0x15CB70) ------------------------------------
            // ctx+0x1248 holds 0x15CB70, called by the sprite flush FUN_0015c2a0 immediately before
            // the vertex transform at 0x15CCB0. It is `ctc2 $zero,$vi1` followed by eleven
            // `vlqi.xyzw vf1..vf11,(vi1++)`: a macro-mode load of the sprite transform matrix and
            // scale/offset vectors from VU0 DATA memory.
            void spriteVu0Load11(uint8_t * /*rdram*/, R5900Context *ctx, PS2Runtime *runtime)
            {
                ctx->vi[1] = 0u;
                ctx->pc = GPR_U32(ctx, 31);
                const uint8_t *mem = runtime->memory().getVU0Data();
                if (mem == nullptr)
                    return;
                for (int i = 1; i <= 11; ++i)
                {
                    const uint32_t addr = ((uint32_t)ctx->vi[1] & 0x3FFu) << 4;
                    std::memcpy(&ctx->vu0_vf[i], mem + addr, 16u);
                    ctx->vi[1] = static_cast<uint16_t>(ctx->vi[1] + 1u);
                }
                if (!tol::env::present("TOL_TRACE_VU0MEM") || traceDumped_)
                    return;
                traceDumped_ = true;
                std::fprintf(stderr, "[vu0mem] first 12 qwords of VU0 data memory:");
                for (uint32_t q = 0u; q < 12u; ++q)
                {
                    uint64_t lo = 0u, hi = 0u;
                    std::memcpy(&lo, mem + q * 16u, 8u);
                    std::memcpy(&hi, mem + q * 16u + 8u, 8u);
                    std::fprintf(stderr, " [%02u]=%016llX%016llX", q, static_cast<unsigned long long>(hi),
                                 static_cast<unsigned long long>(lo));
                }
                std::fprintf(stderr, "\n");
            }

            // ---- VU0 data-memory overrides -------------------------------------------------------
            // 0x15C740 / 0x15C760 / 0x15BF60 are the other macro-mode `vlqi`/`vsqi` users in the
            // sprite path. The corpus emits those opcodes as READ128/WRITE128 at (vi & 0x3FF) << 4,
            // i.e. an EE address, but the hardware address is VU0 data memory (0x11004000 =
            // PS2Memory::getVU0Data(), 256 qwords). The overrides perform the hardware access.
            void spriteVu0WriteIndexed(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                uint8_t *mem = runtime->memory().getVU0Data();
                const uint32_t offset = vu0DataByteOffset(GPR_U32(ctx, 5));
                const uint32_t source = GPR_U32(ctx, 6);
                if (mem != nullptr && offset + 16u <= kVU0DataBytes)
                {
                    const __m128i value = runtime->Load128(rdram, ctx, source);
                    std::memcpy(mem + offset, &value, 16u);
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            void spriteVu0ReadIndexed(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                const uint8_t *mem = runtime->memory().getVU0Data();
                const uint32_t offset = vu0DataByteOffset(GPR_U32(ctx, 5));
                const uint32_t destination = GPR_U32(ctx, 6);
                if (mem != nullptr && offset + 16u <= kVU0DataBytes)
                {
                    __m128i value{};
                    std::memcpy(&value, mem + offset, 16u);
                    runtime->Store128(rdram, ctx, destination, value);
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            void spriteVu0Matrix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                uint8_t *mem = runtime->memory().getVU0Data();
                if (mem == nullptr)
                {
                    ctx->pc = GPR_U32(ctx, 31);
                    return;
                }
                const uint32_t matrixAddress = GPR_U32(ctx, 5);
                const __m128 m1 = _mm_castsi128_ps(runtime->Load128(rdram, ctx, matrixAddress + 0x00u));
                const __m128 m2 = _mm_castsi128_ps(runtime->Load128(rdram, ctx, matrixAddress + 0x10u));
                const __m128 m3 = _mm_castsi128_ps(runtime->Load128(rdram, ctx, matrixAddress + 0x20u));
                const __m128 m4 = _mm_castsi128_ps(runtime->Load128(rdram, ctx, matrixAddress + 0x30u));
                // vlqi vf5..vf8, vi1 (vi1 = 0x1B) - the pending clip vectors, read before the matrix
                // is stored.
                __m128 v5{}, v6{}, v7{}, v8{};
                std::memcpy(&v5, mem + vu0DataByteOffset(0x1Bu) + 0x00u, 16u);
                std::memcpy(&v6, mem + vu0DataByteOffset(0x1Cu) + 0x00u, 16u);
                std::memcpy(&v7, mem + vu0DataByteOffset(0x1Du) + 0x00u, 16u);
                std::memcpy(&v8, mem + vu0DataByteOffset(0x1Eu) + 0x00u, 16u);
                // vsqi vf1..vf4, (vi1++) - vi1 advanced past the four loads (0x1B..0x1E), so these
                // go to 0x1F..0x22.
                std::memcpy(mem + vu0DataByteOffset(0x1Fu) + 0x00u, &m1, 16u);
                std::memcpy(mem + vu0DataByteOffset(0x20u) + 0x00u, &m2, 16u);
                std::memcpy(mem + vu0DataByteOffset(0x21u) + 0x00u, &m3, 16u);
                std::memcpy(mem + vu0DataByteOffset(0x22u) + 0x00u, &m4, 16u);
                // vf10..vf13 = vf5*m.x + vf6*m.y + vf7*m.z + vf8*m.w for each matrix column; stored
                // at 0x00..0x03.
                const auto transform = [](const __m128 &a, const __m128 &b, const __m128 &c, const __m128 &d,
                                          const __m128 &column) {
                    __m128 acc = _mm_mul_ps(a, _mm_shuffle_ps(column, column, _MM_SHUFFLE(0, 0, 0, 0)));
                    acc = _mm_add_ps(acc, _mm_mul_ps(b, _mm_shuffle_ps(column, column, _MM_SHUFFLE(1, 1, 1, 1))));
                    acc = _mm_add_ps(acc, _mm_mul_ps(c, _mm_shuffle_ps(column, column, _MM_SHUFFLE(2, 2, 2, 2))));
                    return _mm_add_ps(acc, _mm_mul_ps(d, _mm_shuffle_ps(column, column, _MM_SHUFFLE(3, 3, 3, 3))));
                };
                const __m128 r1 = transform(v5, v6, v7, v8, m1);
                const __m128 r2 = transform(v5, v6, v7, v8, m2);
                const __m128 r3 = transform(v5, v6, v7, v8, m3);
                const __m128 r4 = transform(v5, v6, v7, v8, m4);
                std::memcpy(mem + vu0DataByteOffset(0x00u), &r1, 16u);
                std::memcpy(mem + vu0DataByteOffset(0x01u), &r2, 16u);
                std::memcpy(mem + vu0DataByteOffset(0x02u), &r3, 16u);
                std::memcpy(mem + vu0DataByteOffset(0x03u), &r4, 16u);
                ctx->pc = GPR_U32(ctx, 31);
            }

            static void vu0MatrixCompose(const uint8_t *mem, uint8_t *memWrite, const uint32_t *aBase,
                                         const uint32_t *bBase, uint32_t outBase)
            {
                __m128 a[4], b[4];
                for (int i = 0; i < 4; ++i)
                {
                    std::memcpy(&a[i], mem + vu0DataByteOffset(aBase[i]) + 0x00u, 16u);
                    std::memcpy(&b[i], mem + vu0DataByteOffset(bBase[i]) + 0x00u, 16u);
                }
                for (int j = 0; j < 4; ++j)
                {
                    // vf10..vf13 = vf5*vf1[x/y/z/w] + vf6*... + vf7*... + vf8*... for each column.
                    __m128 acc = _mm_mul_ps(a[0], _mm_shuffle_ps(b[j], b[j], _MM_SHUFFLE(0, 0, 0, 0)));
                    acc = _mm_add_ps(acc, _mm_mul_ps(a[1], _mm_shuffle_ps(b[j], b[j], _MM_SHUFFLE(1, 1, 1, 1))));
                    acc = _mm_add_ps(acc, _mm_mul_ps(a[2], _mm_shuffle_ps(b[j], b[j], _MM_SHUFFLE(2, 2, 2, 2))));
                    acc = _mm_add_ps(acc, _mm_mul_ps(a[3], _mm_shuffle_ps(b[j], b[j], _MM_SHUFFLE(3, 3, 3, 3))));
                    std::memcpy(memWrite + vu0DataByteOffset(outBase + j) + 0x00u, &acc, 16u);
                }
            }

            // 0x15C780: copy four qwords from a pointer into VU0 data memory at qword index a1.
            void spriteVu0WriteBlock4(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                uint8_t *mem = runtime->memory().getVU0Data();
                const uint32_t index = GPR_U32(ctx, 5) & 0x3FFu;
                const uint32_t src = GPR_U32(ctx, 6);
                if (mem != nullptr)
                {
                    for (uint32_t i = 0u; i < 4u; ++i)
                    {
                        const __m128i value = runtime->Load128(rdram, ctx, src + i * 16u);
                        const uint32_t off = vu0DataByteOffset(index + i);
                        if (off + 16u <= kVU0DataBytes)
                            std::memcpy(mem + off, &value, 16u);
                    }
                    ctx->vi[1] = static_cast<uint16_t>((index + 4u) & 0x3FFu);
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            // 0x15C7B0: read four qwords from VU0 data memory at qword index a1 into a pointer.
            void spriteVu0ReadBlock4(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                const uint8_t *mem = runtime->memory().getVU0Data();
                const uint32_t index = GPR_U32(ctx, 5) & 0x3FFu;
                const uint32_t dst = GPR_U32(ctx, 6);
                if (mem != nullptr)
                {
                    for (uint32_t i = 0u; i < 4u; ++i)
                    {
                        __m128i value{};
                        const uint32_t off = vu0DataByteOffset(index + i);
                        if (off + 16u <= kVU0DataBytes)
                            std::memcpy(&value, mem + off, 16u);
                        runtime->Store128(rdram, ctx, dst + i * 16u, value);
                    }
                    ctx->vi[1] = static_cast<uint16_t>((index + 4u) & 0x3FFu);
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            // 0x15BEE0: q27..q30 = q19..q22 * q23..q26 (pending clip vectors for the 2D/sprite transform).
            void spriteVu0MatrixBEE0(uint8_t * /*rdram*/, R5900Context *ctx, PS2Runtime *runtime)
            {
                uint8_t *mem = runtime->memory().getVU0Data();
                if (mem != nullptr)
                {
                    const uint32_t aBase[4] = {0x13u, 0x14u, 0x15u, 0x16u};
                    const uint32_t bBase[4] = {0x17u, 0x18u, 0x19u, 0x1Au};
                    vu0MatrixCompose(mem, mem, aBase, bBase, 0x1Bu);
                    ctx->vi[1] = 0x1Fu;
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            // 0x15BFF0: read q43..q46 and pending q27..q30, store the matrix to q31..q34 and its
            // product to q0..q3. Kept disabled until proven safe (see installLoaders).
            void spriteVu0MatrixBFF0(uint8_t * /*rdram*/, R5900Context *ctx, PS2Runtime *runtime)
            {
                uint8_t *mem = runtime->memory().getVU0Data();
                if (mem != nullptr)
                {
                    uint8_t matrix[4 * 16];
                    for (uint32_t i = 0u; i < 4u; ++i)
                    {
                        const uint32_t off = vu0DataByteOffset(0x2Bu + i);
                        std::memcpy(matrix + i * 16u, mem + off, 16u);
                        const uint32_t dst = vu0DataByteOffset(0x1Fu + i);
                        std::memcpy(mem + dst, matrix + i * 16u, 16u);
                    }
                    const uint32_t aBase[4] = {0x1Bu, 0x1Cu, 0x1Du, 0x1Eu};
                    const uint32_t bBase[4] = {0x1Fu, 0x20u, 0x21u, 0x22u};
                    vu0MatrixCompose(mem, mem, aBase, bBase, 0x00u);
                    ctx->vi[1] = 0x2Fu;
                    ctx->vi[2] = 0x23u;
                    ctx->vi[3] = 4u;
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
                const uint32_t index = GPR_U32(ctx, 5) & 0x3FFu;
                if (mem != nullptr)
                {
                    uint32_t bits = 0u;
                    std::memcpy(&bits, &ctx->f[12], 4u);
                    const uint32_t off = vu0DataByteOffset(index) + lane * 4u;
                    if (off + 4u <= kVU0DataBytes)
                        std::memcpy(mem + off, &bits, 4u);
                    ctx->vi[1] = static_cast<uint16_t>((index + 1u) & 0x3FFu);
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            // 0x15C7F0: copy q35..q38 into q11..q14.
            void spriteVu0MoveBlock4(uint8_t * /*rdram*/, R5900Context *ctx, PS2Runtime *runtime)
            {
                uint8_t *mem = runtime->memory().getVU0Data();
                if (mem != nullptr)
                {
                    for (uint32_t i = 0u; i < 4u; ++i)
                    {
                        const uint32_t src = vu0DataByteOffset(0x23u + i);
                        const uint32_t dst = vu0DataByteOffset(0x0Bu + i);
                        std::memcpy(mem + dst, mem + src, 16u);
                    }
                    ctx->vi[1] = 0x27u;
                    ctx->vi[2] = 0x0Fu;
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            // 0x104510 / 0x104550: generic one-qword VU0 data write/read (index in a0/a1).
            void spriteVu0WriteOneQword(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                uint8_t *mem = runtime->memory().getVU0Data();
                const uint32_t index = GPR_U32(ctx, 4) & 0x3FFu;
                const uint32_t src = GPR_U32(ctx, 5);
                if (mem != nullptr)
                {
                    const __m128i value = runtime->Load128(rdram, ctx, src);
                    const uint32_t off = vu0DataByteOffset(index);
                    if (off + 16u <= kVU0DataBytes)
                        std::memcpy(mem + off, &value, 16u);
                    ctx->vi[1] = static_cast<uint16_t>((index + 1u) & 0x3FFu);
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            void spriteVu0ReadOneQword(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                const uint8_t *mem = runtime->memory().getVU0Data();
                const uint32_t dst = GPR_U32(ctx, 4);
                const uint32_t index = GPR_U32(ctx, 5) & 0x3FFu;
                if (mem != nullptr)
                {
                    __m128i value{};
                    const uint32_t off = vu0DataByteOffset(index);
                    if (off + 16u <= kVU0DataBytes)
                        std::memcpy(&value, mem + off, 16u);
                    runtime->Store128(rdram, ctx, dst, value);
                    ctx->vi[1] = static_cast<uint16_t>((index + 1u) & 0x3FFu);
                }
                ctx->pc = GPR_U32(ctx, 31);
            }

            void installLoaders(PS2Runtime &runtime)
            {
                if (runtime.lookupFunction(0x0015CB70u) != nullptr)
                    runtime.replaceFunction(0x0015CB70u,
                                            [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                                                instance().spriteVu0Load11(rdram, ctx, rt);
                                            });

                const char *local = tol::env::cstr("TOL_VU0_LOCAL");
                if (local != nullptr && local[0] == '0' && local[1] == '\0')
                    return;

                struct Entry
                {
                    uint32_t pc;
                    PS2Runtime::RecompiledFunction replacement;
                };
                const Entry entries[] = {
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
                    // Kept disabled until proven safe: the generic VU0 save/restore pair and the 3D matrix
                    // helpers are not needed by the 2D title sprite path and were not part of the card-path
                    // fix.
                    // {0x0015BFF0u, spriteVu0MatrixBFF0},
                    // {0x0015C6E0u, spriteVu0SetLaneX},
                    // {0x0015C700u, spriteVu0SetLaneY},
                    // {0x0015C720u, spriteVu0SetLaneZ},
                    // {0x0015C7F0u, spriteVu0MoveBlock4},
                    // {0x00104510u, spriteVu0WriteOneQword},
                    // {0x00104550u, spriteVu0ReadOneQword},
                };
                for (const Entry &entry : entries)
                {
                    if (runtime.lookupFunction(entry.pc) != nullptr)
                        runtime.replaceFunction(entry.pc, entry.replacement);
                    else
                        std::fprintf(stderr, "[vu0local] 0x%08X missing from the function table\n", entry.pc);
                }
                std::fprintf(stderr,
                             "[vu0local] VU0 data-memory overrides installed (15C740/15C760/15BF60)\n");
            }

            // Hardware/BIOS-provided VU0 data memory. The sprite transform at 0x15CCB0 takes its matrix and
            // scale vectors from VU0 data memory (loaded by 0x15CB70 with `vlqi`), and nothing in the game's
            // EE code writes that memory - measured: no EE store, no VIF0 DMA, no 0x1100xxxx reference
            // anywhere. The reference image is therefore captured from PCSX2 at the logo-card flush and
            // loaded here. Kept as a file so no game data lives in the source tree.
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
