file(SHA256 "${PROVIDER}" digest)
string(TOUPPER "${digest}" digest)
set(KEIL_MANIFEST "{\"versions\":[{\"abiProfile\":\"v543\",\"targets\":[{\"backupRelativePath\":\"UVAC.Original.dll\",\"sha256\":\"${digest}\"}]}]}")
configure_file("${TEMPLATE}" "${HEADER}" @ONLY)
