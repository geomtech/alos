#include <stdio.h>

#include "base/at_exit.h"
#include "base/check.h"
#include "base/feature_list.h"
#include "third_party/blink/renderer/platform/wtf/allocator/partitions.h"
#include "third_party/blink/renderer/platform/wtf/text/atomic_string.h"
#include "third_party/blink/renderer/platform/wtf/text/wtf_string.h"
#include "third_party/blink/renderer/platform/wtf/vector.h"
#include "third_party/blink/renderer/platform/wtf/wtf.h"

int main() {
  base::AtExitManager at_exit;
  CHECK(base::FeatureList::InitInstance("", ""));
  blink::Partitions::Initialize();
  blink::InitializeWtf();
  CHECK(blink::IsMainThread());

  constexpr char text[] = "ALOS \xc3\xa9 \xf0\x9f\x8c\x8d";
  blink::String decoded = blink::String::FromUTF8(text);
  CHECK(!decoded.IsNull());
  CHECK_EQ(decoded.Utf8(), text);
  CHECK(blink::String::FromUTF8("\xc3").IsNull());

  blink::Vector<blink::AtomicString> strings;
  strings.push_back(blink::AtomicString(decoded));
  strings.push_back(blink::AtomicString(blink::String::FromUTF8(text)));
  CHECK_EQ(strings[0].Impl(), strings[1].Impl());

  puts("blink-wtf-smoke: PASS");
  return 0;
}
