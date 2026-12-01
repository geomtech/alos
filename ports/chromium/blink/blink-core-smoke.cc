#include <stdio.h>

#include "base/at_exit.h"
#include "base/check.h"
#include "base/feature_list.h"
#include "third_party/blink/renderer/core/html/parser/html_parser_options.h"
#include "third_party/blink/renderer/core/html/parser/html_token.h"
#include "third_party/blink/renderer/core/html/parser/html_tokenizer.h"
#include "third_party/blink/renderer/platform/text/segmented_string.h"
#include "third_party/blink/renderer/platform/wtf/allocator/partitions.h"
#include "third_party/blink/renderer/platform/wtf/text/wtf_string.h"
#include "third_party/blink/renderer/platform/wtf/wtf.h"

int main() {
  base::AtExitManager at_exit;
  CHECK(base::FeatureList::InitInstance("", ""));
  blink::Partitions::Initialize();
  blink::InitializeWtf();

  blink::HTMLTokenizer tokenizer{blink::HTMLParserOptions{}};
  blink::SegmentedString input(
      blink::String::FromUTF8("<P DATA-KIND='v'>A &amp; B</P>"));

  const blink::HTMLToken* token = tokenizer.NextToken(input);
  CHECK(token && token->GetType() == blink::HTMLToken::kStartTag);
  CHECK(token->GetName().AsString() == "p");
  CHECK(token->Attributes().size() == 1);
  CHECK(token->Attributes()[0].GetName() == "data-kind");
  CHECK(token->Attributes()[0].Value() == "v");

  tokenizer.ClearToken();
  token = tokenizer.NextToken(input);
  CHECK(token && token->GetType() == blink::HTMLToken::kCharacter);
  CHECK(token->Characters().AsString() == "A & B");

  tokenizer.ClearToken();
  token = tokenizer.NextToken(input);
  CHECK(token && token->GetType() == blink::HTMLToken::kEndTag);
  CHECK(token->GetName().AsString() == "p");
  puts("blink-core-smoke: PASS");
  return 0;
}
