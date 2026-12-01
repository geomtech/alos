#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>

#include <optional>
#include <utility>

#include "base/at_exit.h"
#include "base/base_paths.h"
#include "base/check.h"
#include "base/feature_list.h"
#include "base/files/file.h"
#include "base/files/file_path.h"
#include "base/files/memory_mapped_file.h"
#include "base/i18n/icu_util.h"
#include "base/path_service.h"
#include "third_party/blink/renderer/platform/text/bidi_paragraph.h"
#include "third_party/blink/renderer/platform/wtf/allocator/partitions.h"
#include "third_party/blink/renderer/platform/wtf/text/wtf_string.h"
#include "third_party/blink/renderer/platform/wtf/wtf.h"

namespace {

void CheckFileRegionUnmap() {
  constexpr base::MemoryMappedFile::Region kMagicRegion{2, 2};
  unsigned char resident = 0;
  void* page;
  {
    base::File file(base::FilePath("/icudtl.dat"),
                    base::File::FLAG_OPEN | base::File::FLAG_READ);
    base::MemoryMappedFile mapping;
    CHECK(mapping.Initialize(std::move(file), kMagicRegion));
    CHECK(mapping.data()[0] == 0xda && mapping.data()[1] == 0x27);
    page = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(mapping.data()) -
                                   kMagicRegion.offset);
    CHECK(mincore(page, 1, &resident) == 0 && resident == 1);
  }
  CHECK(mincore(page, 1, &resident) == -1 && errno == ENOMEM);
}

}  // namespace

int main() {
  base::AtExitManager at_exit;
  CHECK(base::FeatureList::InitInstance("", ""));
  CHECK(base::PathService::OverrideAndCreateIfNeeded(
      base::DIR_ASSETS, base::FilePath("/"), true, false));
  CheckFileRegionUnmap();
  CHECK(base::i18n::InitializeICU());
  blink::Partitions::Initialize();
  blink::InitializeWtf();

  const blink::String text(u"\u05d0\u05d1\u05d2 abc");
  blink::BidiParagraph paragraph;
  CHECK(paragraph.SetParagraph(text, std::nullopt));
  CHECK(paragraph.BaseDirection() == blink::TextDirection::kRtl);
  CHECK(!paragraph.IsUnidirectional());

  blink::BidiParagraph::Runs visual_runs;
  paragraph.GetVisualRuns(text, &visual_runs);
  CHECK(visual_runs.size() == 2);
  CHECK(visual_runs[0] == blink::BidiParagraph::Run(4, 7, 2));
  CHECK(visual_runs[1] == blink::BidiParagraph::Run(0, 4, 1));
  puts("blink-platform-smoke: PASS");
  return 0;
}
