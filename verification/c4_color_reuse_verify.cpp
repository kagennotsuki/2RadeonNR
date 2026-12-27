#include <cstdio>
#include <cstdlib>
#include "nr_c4_color_reuse.h"

static int g_pass = 0;
static int g_fail = 0;

static void Expect(bool cond, const char* name) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::fprintf(stderr, "[FAIL] %s\n", name);
    }
}

static C4ColorReuseInput MakeActiveC4() {
    C4ColorReuseInput in{};
    in.bformOn = true;
    in.bformReady = true;
    in.c4DevLost = false;
    in.c4HandoffSeen = true;
    in.inputWidth = 1280;
    in.inputHeight = 720;
    in.inputFormat = DXGI_FORMAT_R11G11B10_FLOAT;
    in.outputWidth = 2560;
    in.outputHeight = 1440;
    in.allocColorW = 1280;
    in.allocColorH = 720;
    in.allocColorFormat = DXGI_FORMAT_R11G11B10_FLOAT;
    in.allocOutW = 2560;
    in.allocOutH = 1440;
    in.upW = 2560;
    in.upH = 1440;
    return in;
}

int main() {
    // 1. UE5 RenderTargetPool transient pColor height padding (1280x720 -> 1280x1024)
    {
        auto in = MakeActiveC4();
        in.inputWidth = 1280;
        in.inputHeight = 1024;
        Expect(CanReuseC4ColorSlotsPolicy(in), "ue5_pool_extent_padding_reuses_c4");
    }

    // 2. Compatible HDR format toggle with unchanged or padded extent
    {
        auto in = MakeActiveC4();
        in.inputFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
        Expect(CanReuseC4ColorSlotsPolicy(in), "c4_hdr_format_toggle_reuses");

        in.inputHeight = 1024;
        Expect(CanReuseC4ColorSlotsPolicy(in), "c4_hdr_format_and_extent_reuses");
    }

    // 3. Incompatible format must still trigger rebuild
    {
        auto in = MakeActiveC4();
        in.inputFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        Expect(!CanReuseC4ColorSlotsPolicy(in), "incompatible_format_rejects_reuse");
    }

    // 4. Real output resolution change must trigger rebuild
    {
        auto in = MakeActiveC4();
        in.outputWidth = 3840;
        in.outputHeight = 2160;
        Expect(!CanReuseC4ColorSlotsPolicy(in), "output_resize_rejects_reuse");
    }

    // 5. Degraded / unready C4 states must never skip pColor rebuild
    {
        auto in = MakeActiveC4();
        in.inputHeight = 1024;

        auto devLost = in; devLost.c4DevLost = true;
        Expect(!CanReuseC4ColorSlotsPolicy(devLost), "c4_dev_lost_rejects_reuse");

        auto noHandoff = in; noHandoff.c4HandoffSeen = false;
        Expect(!CanReuseC4ColorSlotsPolicy(noHandoff), "c4_no_handoff_rejects_reuse");

        auto notReady = in; notReady.bformReady = false;
        Expect(!CanReuseC4ColorSlotsPolicy(notReady), "bform_not_ready_rejects_reuse");
    }

    // 6. Zero dimensions rejected
    {
        auto in = MakeActiveC4();
        in.inputWidth = 0;
        Expect(!CanReuseC4ColorSlotsPolicy(in), "zero_input_width_rejects_reuse");
    }

    // 7. Effective render size resolution
    {
        const AdapterExtent adapterSz{ 1280, 720 };
        auto r1 = ResolveEffectiveRenderSizePolicy(&adapterSz, 960, 540, 1280, 1024);
        Expect(r1.width == 1280 && r1.height == 720, "adapter_render_size_wins");

        auto r2 = ResolveEffectiveRenderSizePolicy(nullptr, 1280, 720, 1280, 1024);
        Expect(r2.width == 1280 && r2.height == 720, "xess_input_size_ignores_pool_padding");

        auto r3 = ResolveEffectiveRenderSizePolicy(nullptr, 0, 0, 1280, 1024);
        Expect(r3.width == 1280 && r3.height == 1024, "zero_xess_input_falls_back_to_phys");

        auto r4 = ResolveEffectiveRenderSizePolicy(nullptr, 1920, 1080, 1280, 1024);
        Expect(r4.width == 1280 && r4.height == 1024, "oversized_xess_input_falls_back_to_phys");
    }

    std::printf("[c4_color_reuse_verify] pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
