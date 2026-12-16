/**
 * @file tests/unit/test_crypto.cpp
 * @brief Test src/crypto.*.
 */
// test includes
#include "../certificate_test_utils.h"
#include "../tests_common.h"

// standard includes
#include <string>
#include <string_view>
#include <vector>

// lib includes
#include <openssl/x509.h>

// local includes
#include <src/crypto.h>
#include <src/utility.h>

TEST(CryptoTest, GeneratedCredentialsExposeSubjectAndVerifySignatures) {
  constexpr std::string_view common_name = "Sunshine Test Host";
  constexpr std::string_view payload = "payload";

  auto creds = crypto::gen_creds(common_name, 2048);
  ASSERT_FALSE(creds.x509.empty());
  ASSERT_FALSE(creds.pkey.empty());

  auto cert = crypto::x509(creds.x509);
  auto pkey = crypto::pkey(creds.pkey);
  ASSERT_NE(cert.get(), nullptr);
  ASSERT_NE(pkey.get(), nullptr);

  const auto subject = X509_get_subject_name(cert.get());
  ASSERT_NE(subject, nullptr);

  const auto common_name_index = X509_NAME_get_index_by_NID(subject, NID_commonName, -1);
  ASSERT_GE(common_name_index, 0);
  const auto common_name_entry = X509_NAME_get_entry(subject, common_name_index);
  ASSERT_NE(common_name_entry, nullptr);
  const auto common_name_data = X509_NAME_ENTRY_get_data(common_name_entry);
  ASSERT_NE(common_name_data, nullptr);

  unsigned char *common_name_utf8 = nullptr;
  const auto free_common_name = util::fail_guard([&common_name_utf8] {
    OPENSSL_free(common_name_utf8);
  });
  const auto common_name_length = ASN1_STRING_to_UTF8(&common_name_utf8, common_name_data);
  ASSERT_GE(common_name_length, 0);
  ASSERT_NE(common_name_utf8, nullptr);
  const std::string_view parsed_common_name {
    reinterpret_cast<const char *>(common_name_utf8),
    static_cast<std::size_t>(common_name_length)
  };
  ASSERT_EQ(parsed_common_name, common_name);

  ASSERT_FALSE(crypto::signature(cert).empty());

  const auto signature = crypto::sign256(pkey, payload);
  ASSERT_FALSE(signature.empty());
  ASSERT_TRUE(crypto::verify256(cert, payload, {reinterpret_cast<const char *>(signature.data()), signature.size()}));
}

TEST(CryptoTest, CertificateSignaturePreservesBinaryBytes) {
  constexpr std::uint32_t key_bits = 2048;
  const auto creds = crypto::gen_creds("Sunshine Signature Test", key_bits);
  const auto cert = crypto::x509(creds.x509);
  ASSERT_NE(cert.get(), nullptr);

  const auto der_size = i2d_X509(cert.get(), nullptr);
  ASSERT_GT(der_size, 0);
  std::vector<unsigned char> der(static_cast<std::size_t>(der_size));
  auto *write_cursor = der.data();
  ASSERT_EQ(i2d_X509(cert.get(), &write_cursor), der_size);

  // The final DER field contains the RSA signature. Include every byte value,
  // including embedded NULs, to verify that extraction preserves binary data.
  constexpr std::size_t signature_size = key_bits / 8;
  ASSERT_GT(der.size(), signature_size);
  for (std::size_t i = 0; i < signature_size; ++i) {
    der[der.size() - signature_size + i] = static_cast<unsigned char>(i);
  }

  const auto *read_cursor = der.data();
  const crypto::x509_t binary_cert {d2i_X509(nullptr, &read_cursor, der_size)};
  ASSERT_NE(binary_cert.get(), nullptr);
  const std::string_view expected_signature {
    reinterpret_cast<const char *>(der.data() + der.size() - signature_size),
    signature_size
  };
  EXPECT_EQ(crypto::signature(binary_cert), expected_signature);
}

namespace {
  /**
   * @brief Decode a hexadecimal test vector in its written byte order.
   *
   * @param hex Hexadecimal digits.
   * @return Decoded bytes.
   */
  crypto::aes_t vector_bytes(const std::string &hex) {
    const auto decoded = util::from_hex_vec(hex, true);
    return {decoded.begin(), decoded.end()};
  }

  /**
   * @brief View bytes as the ciphertext argument of a cipher.
   *
   * @param bytes Bytes to view.
   * @return View over the same bytes.
   */
  std::string_view as_view(const crypto::aes_t &bytes) {
    return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
  }

  // NIST SP 800-38A, F.2.2 CBC-AES128.Decrypt.
  const std::string nist_key = "2b7e151628aed2a6abf7158809cf4f3c";
  const std::string nist_iv = "000102030405060708090a0b0c0d0e0f";
  const std::string nist_ciphertext =
    "7649abac8119b246cee98e9b12e9197d"
    "5086cb9b507219ee95db113a917678b2"
    "73bed6b8e3c1743b7116e69e22229516"
    "3ff1caa1681fac09120eca307586e1a7";
  const std::string nist_plaintext =
    "6bc1bee22e409f96e93d7e117393172a"
    "ae2d8a571e03ac9c9eb76fac45af8e51"
    "30c81c46a35ce411e5fbc1191a0a52ef"
    "f69f2445df4f9b17ad2b417be66c3710";
}  // namespace

/**
 * @brief AES-128-CBC decryption reproduces the NIST vector and starts every call from that call's IV.
 */
TEST(CryptoTest, CbcDecryptMatchesNistVectorAndUsesEachCallsIv) {
  crypto::cipher::cbc_t cbc {vector_bytes(nist_key), false};
  const auto ciphertext = vector_bytes(nist_ciphertext);
  const auto expected = vector_bytes(nist_plaintext);

  auto iv = vector_bytes(nist_iv);
  std::vector<std::uint8_t> plaintext;
  ASSERT_EQ(cbc.decrypt(as_view(ciphertext), plaintext, &iv), 0);
  EXPECT_EQ(plaintext, expected);

  // CBC chains each block to the previous ciphertext block, so block 2 decrypts alone with block 1 as its IV.
  crypto::aes_t block_one_as_iv {ciphertext.begin(), ciphertext.begin() + 16};
  const crypto::aes_t block_two {ciphertext.begin() + 16, ciphertext.begin() + 32};
  ASSERT_EQ(cbc.decrypt(as_view(block_two), plaintext, &block_one_as_iv), 0);
  EXPECT_EQ(plaintext, crypto::aes_t(expected.begin() + 16, expected.begin() + 32));
}

/**
 * @brief Padded AES-128-CBC decryption strips valid PKCS#7 padding and rejects invalid padding.
 */
TEST(CryptoTest, CbcDecryptStripsValidPaddingAndRejectsInvalidPadding) {
  crypto::cipher::cbc_t cbc {vector_bytes(nist_key), true};

  // The NIST block 1 plaintext followed by a full PKCS#7 block, encrypted by `openssl enc -aes-128-cbc`.
  const auto padded_ciphertext = vector_bytes("7649abac8119b246cee98e9b12e9197d8964e0b149c10b7b682e6e39aaeb731c");
  auto iv = vector_bytes(nist_iv);
  std::vector<std::uint8_t> plaintext;
  ASSERT_EQ(cbc.decrypt(as_view(padded_ciphertext), plaintext, &iv), 0);
  EXPECT_EQ(plaintext, vector_bytes(nist_plaintext.substr(0, 32)));

  // The final NIST plaintext block ends in 0x10 without fifteen more 0x10 bytes, so it is not PKCS#7 padding.
  iv = vector_bytes(nist_iv);
  EXPECT_EQ(cbc.decrypt(as_view(vector_bytes(nist_ciphertext)), plaintext, &iv), -1);
}

TEST(CryptoTest, CertificateChainRequiresExactPairedIdentity) {
  const auto issuer_credentials = test_utils::certificates::generate_ca_credentials();
  const auto derived_credentials = test_utils::certificates::generate_derived_leaf(issuer_credentials);
  auto paired_certificate = crypto::x509(issuer_credentials.x509);
  auto derived_certificate = crypto::x509(derived_credentials.x509);

  crypto::cert_chain_t certificate_chain;
  certificate_chain.add(crypto::x509(issuer_credentials.x509));

  EXPECT_EQ(certificate_chain.verify(paired_certificate.get()), nullptr);
  EXPECT_NE(certificate_chain.verify(derived_certificate.get()), nullptr);
}
