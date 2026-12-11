/** Tests of DXBC output for source-alpha MIN/MAX blending. */
#include "rex_test.h"

#include <array>
#include <bit>
#include <cstring>
#include <vector>

#include "gpu/xenos/pipeline/shader/dxbc.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"
#include "gpu/xenos/xenos_settings.h"
#include <rex/string/text.h>
#include <rex/xenos/ucode.h>

namespace {
using rex::u32;
struct TestXenosSettings : rex::gpu::XenosSettings {};

std::vector<u32> TranslateColor0(bool color, bool alpha, bool rov = false) {
  using namespace rex::gpu;
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12);
  ucode[1] = std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kExecEnd) << 12;
  ucode[3] = (1 << 15) | (0b1111 << 16);
  ucode[5] = (std::to_underlying(rex::xenos::ucode::AluVectorOpcode::kMax) << 24) |
             (u32{0b111} << 29);
  TestXenosSettings settings;
  DXBCOptions options;
  DXBCShaderTranslator translator(settings, options, GraphicsProvider::GPUVendorID::kNvidia,
                                  false, rov);
  DXBCShader shader(rex::xenos::ShaderType::kPixel, 1, ucode.data(), ucode.size(),
                    std::endian::native);
  rex::string::StringBuffer disassembly;
  shader.AnalyzeUcode(disassembly, "");
  DXBCShaderTranslator::Modification modification(
      translator.GetDefaultPixelShaderModification(shader.GetDynamicAddressableRegisterCount(2)));
  modification.pixel.rt0_premultiply_color_by_source_alpha = color;
  modification.pixel.rt0_premultiply_alpha_by_source_alpha = alpha;
  auto* translation = shader.GetOrCreateTranslation(modification.value);
  REQUIRE(translator.TranslateAnalyzedShader(*translation));
  const auto& binary = translation->GetTranslatedBinary();
  std::vector<u32> words(binary.size() / sizeof(u32));
  std::memcpy(words.data(), binary.data(), binary.size());
  return words;
}

struct Instructions {
  u32 mul = 0;
  u32 flag_tests = 0;
};

Instructions CountInstructions(const std::vector<u32>& words) {
  using namespace rex::gpu::dxbc;
  REQUIRE(words.size() >= 8);
  REQUIRE(words[0] == ContainerHeader::kFourCC);
  const u32 blobs = words[7];
  REQUIRE(words.size() >= 8 + blobs);
  for (u32 b = 0; b < blobs; ++b) {
    const size_t offset = words[8 + b] / sizeof(u32);
    REQUIRE(offset + 4 <= words.size());
    if (words[offset] != std::to_underlying(BlobHeader::FourCC::kShaderEx)) continue;
    const size_t end = offset + 2 + words[offset + 1] / sizeof(u32);
    REQUIRE(end <= words.size());
    Instructions result;
    for (size_t i = offset + 4; i < end;) {
      const u32 token = words[i];
      const auto opcode = static_cast<Opcode>(token & 0x7FF);
      const u32 length = (token >> 24) & 0x7F;
      REQUIRE(length != 0);
      REQUIRE(i + length <= end);
      if (opcode == Opcode::kMul) ++result.mul;
      if (opcode == Opcode::kAnd) {
        for (size_t j = i + 1; j < i + length; ++j) {
          if (words[j] == (u32{1} << 21) || words[j] == (u32{1} << 25) ||
              words[j] == ((u32{1} << 21) | (u32{1} << 25))) ++result.flag_tests;
        }
      }
      i += length;
    }
    return result;
  }
  FAIL("DXBC has no shader code");
  return {};
}
}  // namespace

REX_TEST_CASE("DXBC RT0 MIN MAX uses only the selected premultiplication", "[gpu][dxbc]") {
  const Instructions plain = CountInstructions(TranslateColor0(false, false));
  CHECK(plain.flag_tests == 0);
  const Instructions color = CountInstructions(TranslateColor0(true, false));
  const Instructions alpha = CountInstructions(TranslateColor0(false, true));
  const Instructions both = CountInstructions(TranslateColor0(true, true));
  CHECK(color.flag_tests == 0);
  CHECK(alpha.flag_tests == 0);
  CHECK(both.flag_tests == 0);
  CHECK(color.mul == plain.mul + 1);
  CHECK(alpha.mul == plain.mul + 1);
  CHECK(both.mul == plain.mul + 2);
  const Instructions rov = CountInstructions(TranslateColor0(false, false, true));
  CHECK(CountInstructions(TranslateColor0(true, false, true)).mul == rov.mul);
  CHECK(CountInstructions(TranslateColor0(false, true, true)).mul == rov.mul);
  CHECK(CountInstructions(TranslateColor0(true, true, true)).mul == rov.mul);
}
