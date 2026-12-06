#include <string>

#include "titan/blob_index.h"
#include "test_framework.h"

using namespace titan;

TEST(BlobIndexEncodeDecodeRoundTrip) {
  BlobIndex index{1234567ULL, 9876543210ULL, 4096ULL};
  const std::string encoded = index.Encode();
  ASSERT_EQ(encoded.size(), kBlobIndexEncodedSize);

  BlobIndex decoded;
  ASSERT_STATUS_OK(BlobIndex::Decode(encoded, &decoded));
  ASSERT_EQ(decoded, index);
  ASSERT_TRUE(decoded == index);
  ASSERT_FALSE(decoded != index);

  BlobIndex zero{0, 0, 12};
  BlobIndex zero_decoded;
  ASSERT_STATUS_OK(BlobIndex::Decode(zero.Encode(), &zero_decoded));
  ASSERT_EQ(zero_decoded, zero);
}

TEST(BlobIndexDecodeRejectsCorruption) {
  BlobIndex index{7, 42, 100};
  std::string encoded = index.Encode();

  std::string bad_length = encoded.substr(0, encoded.size() - 1);
  BlobIndex out;
  ASSERT_FALSE(BlobIndex::Decode(bad_length, &out).ok());

  encoded[5] = static_cast<char>(static_cast<unsigned char>(encoded[5]) ^ 0xFF);
  ASSERT_FALSE(BlobIndex::Decode(encoded, &out).ok());

  encoded = index.Encode();
  encoded[0] = static_cast<char>(0x09);  // unknown version
  ASSERT_FALSE(BlobIndex::Decode(encoded, &out).ok());

  ASSERT_FALSE(BlobIndex::Decode(std::string_view{}, &out).ok());
  ASSERT_FALSE(BlobIndex::Decode(encoded, nullptr).ok());
}

TEST(LsmValueFramingDistinguishesInlineAndBlob) {
  const std::string small = "hello-inline-value";
  const std::string inline_encoded = EncodeInlineValue(small);
  ASSERT_EQ(static_cast<unsigned char>(inline_encoded.front()),
            static_cast<unsigned char>(LsmValueTag::kInline));

  bool is_blob = true;
  std::string inline_value;
  BlobIndex index;
  ASSERT_STATUS_OK(DecodeLsmValue(inline_encoded, &is_blob, &inline_value,
                                  &index));
  ASSERT_FALSE(is_blob);
  ASSERT_EQ(inline_value, small);

  const BlobIndex blob_index{42, 1024, 512};
  const std::string blob_encoded = EncodeBlobValue(blob_index);
  ASSERT_EQ(static_cast<unsigned char>(blob_encoded.front()),
            static_cast<unsigned char>(LsmValueTag::kBlobIndex));
  ASSERT_STATUS_OK(DecodeLsmValue(blob_encoded, &is_blob, &inline_value,
                                &index));
  ASSERT_TRUE(is_blob);
  ASSERT_EQ(index, blob_index);

  std::string garbage;
  garbage.push_back(static_cast<char>(0x7F));
  garbage.append("whatever");
  ASSERT_FALSE(DecodeLsmValue(garbage, &is_blob, &inline_value, &index).ok());
  ASSERT_FALSE(DecodeLsmValue(std::string{}, &is_blob, &inline_value,
                              &index).ok());
}
