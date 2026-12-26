/*
 * Copyright (C) 2026 by Thun Lu. All rights reserved.
 * Author: Thun Lu <thun.lu@zohomail.cn>
 * Repo:   https://github.com/thun-res/vlink
 *  _    __   __      _           __
 * | |  / /  / /     (_) ____    / /__
 * | | / /  / /     / / / __ \  / //_/
 * | |/ /  / /___  / / / / / / / ,<
 * |___/  /_____/ /_/ /_/ /_/ /_/|_|
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

// NOLINTBEGIN

#ifdef VLINK_TEST_SUPPORT_SECURITY

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>

#include <atomic>
#include <memory>
#include <string>
#include <utility>

#include "./common_test.h"

namespace vlink_test_sec {

struct RsaKeyPair {
  std::string public_pem;
  std::string private_pem;
};

inline RsaKeyPair generate_rsa_keypair(int bits = 2048) {
  using EvpPkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
  using EvpPkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
  using BioPtr = std::unique_ptr<BIO, decltype(&BIO_free)>;

  RsaKeyPair kp;
  EvpPkeyCtxPtr gctx{EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), &EVP_PKEY_CTX_free};
  REQUIRE(gctx.get() != nullptr);
  REQUIRE(EVP_PKEY_keygen_init(gctx.get()) > 0);
  REQUIRE(EVP_PKEY_CTX_set_rsa_keygen_bits(gctx.get(), bits) > 0);

  EVP_PKEY* raw_pkey = nullptr;
  REQUIRE(EVP_PKEY_keygen(gctx.get(), &raw_pkey) > 0);
  EvpPkeyPtr pkey{raw_pkey, &EVP_PKEY_free};

  BioPtr pub_bio{BIO_new(BIO_s_mem()), &BIO_free};
  REQUIRE(pub_bio.get() != nullptr);
  REQUIRE(PEM_write_bio_PUBKEY(pub_bio.get(), pkey.get()) == 1);
  char* pub_buf = nullptr;
  const auto pub_len = BIO_get_mem_data(pub_bio.get(), &pub_buf);  // NOLINT(runtime/int,google-runtime-int)
  REQUIRE(pub_len > 0);
  kp.public_pem.assign(pub_buf, static_cast<size_t>(pub_len));

  BioPtr prv_bio{BIO_new(BIO_s_mem()), &BIO_free};
  REQUIRE(prv_bio.get() != nullptr);
  REQUIRE(PEM_write_bio_PrivateKey(prv_bio.get(), pkey.get(), nullptr, nullptr, 0, nullptr, nullptr) == 1);
  char* prv_buf = nullptr;
  const auto prv_len = BIO_get_mem_data(prv_bio.get(), &prv_buf);  // NOLINT(runtime/int,google-runtime-int)
  REQUIRE(prv_len > 0);
  kp.private_pem.assign(prv_buf, static_cast<size_t>(prv_len));

  return kp;
}

template <typename T>
void check_encrypted_delivery(const std::string& url, const T& payload, Security::Config&& pub_cfg = {},
                              Security::Config&& sub_cfg = {}) {
  std::atomic<bool> matched{false};
  SecurityPublisher<T> pub(url, std::move(pub_cfg));
  SecuritySubscriber<T> sub(url, std::move(sub_cfg));

  REQUIRE(
      sub.listen([&payload, &matched](const T& data) { matched.store(data == payload, std::memory_order_release); }));
  REQUIRE(pub.wait_for_subscribers(3s));
  REQUIRE(pub.publish(payload));
  REQUIRE(common_test::wait_until([&matched] { return matched.load(std::memory_order_acquire); }, 5s));
}

inline void check_rsa_delivery(const std::string& url) {
  auto kp = generate_rsa_keypair();

  Security::Config pub_cfg;
  pub_cfg.public_key_pem = std::move(kp.public_pem);
  Security::Config sub_cfg;
  sub_cfg.private_key_pem = std::move(kp.private_pem);
  check_encrypted_delivery(url, Bytes{0xAA, 0xBB, 0xCC}, std::move(pub_cfg), std::move(sub_cfg));
}

inline void check_signed_delivery(const std::string& url) {
  auto recipient = generate_rsa_keypair();
  auto signer = generate_rsa_keypair();

  Security::Config pub_cfg;
  pub_cfg.public_key_pem = std::move(recipient.public_pem);
  pub_cfg.advanced.signing_key_pem = std::move(signer.private_pem);
  Security::Config sub_cfg;
  sub_cfg.private_key_pem = std::move(recipient.private_pem);
  sub_cfg.advanced.verify_key_pem = std::move(signer.public_pem);
  check_encrypted_delivery(url, Bytes{0x11, 0x22, 0x33}, std::move(pub_cfg), std::move(sub_cfg));
}

inline void check_mismatched_private_key(const std::string& url) {
  Security::Config pub_cfg;
  pub_cfg.public_key_pem = generate_rsa_keypair().public_pem;
  Security::Config sub_cfg;
  sub_cfg.private_key_pem = generate_rsa_keypair().private_pem;

  MessageLoop loop;
  bool received = false;
  SecurityPublisher<Bytes> pub(url, std::move(pub_cfg));
  SecuritySubscriber<Bytes> sub(url, std::move(sub_cfg));
  REQUIRE(sub.attach(&loop));
  REQUIRE(sub.listen([&received](const Bytes&) { received = true; }));
  REQUIRE(pub.wait_for_subscribers(3s));
  REQUIRE_EQ(loop.get_task_count(), 0U);
  REQUIRE(pub.publish(Bytes{0x01, 0x02, 0x03}));
  REQUIRE(common_test::wait_until([&loop] { return loop.get_task_count() != 0U; }, 5s));
  REQUIRE(loop.spin_once(false));
  CHECK_FALSE(received);
}

}  // namespace vlink_test_sec

#endif  // VLINK_TEST_SUPPORT_SECURITY

// NOLINTEND
