#pragma once
#include <string>
#include <string_view>

namespace monarch_update {

// Whether the owner of the key signed this text: RSA with 2048 bits, PKCS #1 v1.5 and SHA-256,
// what `openssl dgst -sha256 -sign` makes. The public exponent is 65537. `key` is the modulus and
// `signature` the number that belongs to the text, each as 512 hexadecimal digits.
bool isSigned(std::string_view text, std::string_view signature, std::string_view key);

}  // namespace monarch_update
