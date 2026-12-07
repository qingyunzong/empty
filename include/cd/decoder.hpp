#pragma once

#include "mask.hpp"

#include <string>
#include <utility>

namespace cd {

struct DecoderSnapshot {
  ConfigHandle pda_state;
  std::shared_ptr<const std::string> output_text;
  std::size_t output_size = 0;
  bool finished = false;
};

class ConstrainedDecoder {
 public:
  ConstrainedDecoder(TokenVocab vocabulary, JsonSchemaPtr root_schema = json_any())
      : vocabulary_(std::move(vocabulary)),
        pda_(std::move(root_schema)),
        masks_(vocabulary_) {}

  const TokenVocab& vocabulary() const { return vocabulary_; }
  TokenVocab& vocabulary_mut() { return vocabulary_; }
  PdaEngine& pda() { return pda_; }
  const PdaEngine& pda() const { return pda_; }
  MaskCompiler& masks() { return masks_; }

  std::shared_ptr<const TokenMask> current_mask() {
    return masks_.compile(pda_.state());
  }

  bool apply_current_mask(std::vector<float>& logits) {
    if (logits.size() != vocabulary_.size()) {
      return false;
    }
    current_mask()->apply_to_logits(logits);
    return true;
  }

  bool consume(int token_id) {
    if (token_id < 0 || token_id >= static_cast<int>(vocabulary_.size())) {
      return false;
    }
    const TokenSpec& token = vocabulary_[token_id];
    if (token.stop) {
      if (!pda_.state().accepting()) {
        return false;
      }
      finished_ = true;
      return true;
    }
    if (!pda_.consumeText(token.text)) {
      return false;
    }
    auto next_output = std::make_shared<std::string>(*output_);
    next_output->append(token.text);
    output_ = std::move(next_output);
    finished_ = false;
    return true;
  }

  const std::string& output() const { return *output_; }
  bool finished() const { return finished_; }

  DecoderSnapshot snapshot() const {
    return DecoderSnapshot{pda_.snapshot(), output_, output_->size(),
                           finished_};
  }

  void restore(const DecoderSnapshot& snapshot) {
    pda_.restore(snapshot.pda_state);
    if (snapshot.output_text) {
      output_ = snapshot.output_text;
    }
    finished_ = snapshot.finished;
  }

  std::string last_pda_error() const { return pda_.last_error(); }

 private:
  TokenVocab vocabulary_;
  PdaEngine pda_;
  MaskCompiler masks_;
  std::shared_ptr<const std::string> output_ = std::make_shared<std::string>();
  bool finished_ = false;
};

}  // namespace cd
