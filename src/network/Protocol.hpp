#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace db::net {

constexpr std::uint16_t kDefaultPort = 55432;
constexpr std::uint32_t kMaxRequestBytes = 64u * 1024u;           // 64 KiB
constexpr std::uint32_t kMaxResponseBytes = 16u * 1024u * 1024u;  // 16 MiB

enum class RecvStatus {
    Ok,
    Closed,     // El par cerro la conexion limpiamente (recv == 0 al inicio)
    Truncated,  // El par cerro a mitad de cabecera o cuerpo
    TooLarge,   // La longitud declarada supera el maximo permitido
    Error       // Error de socket (errno != EINTR)
};

// Lee exactamente `n` bytes desde `fd`, reintentando ante lecturas parciales y EINTR.
// Si devuelve false, `bytesRead` indica cuantos bytes se alcanzaron a leer y `status`
// distingue cierre limpio (`Closed`), cierre parcial (`Truncated`) o fallo (`Error`).
bool readExact(int fd,
               void* buffer,
               std::size_t n,
               std::size_t& bytesRead,
               RecvStatus& status,
               std::string& error);

// Escribe todos los `n` bytes hacia `fd`, reintentando ante envios parciales y EINTR.
// Usa MSG_NOSIGNAL en Linux para evitar SIGPIPE si el otro extremo ya cerro.
bool writeAll(int fd, const void* buffer, std::size_t n, std::string& error);

// Envia un mensaje con prefijo de longitud de 4 bytes en orden de red (htonl).
// Rechaza payloads que superen `maxBytes`.
bool sendMessage(int fd,
                 const std::string& payload,
                 std::uint32_t maxBytes,
                 std::string& error);

// Recibe un mensaje con prefijo de longitud de 4 bytes en orden de red (ntohl).
// Verifica `len <= maxBytes` ANTES de reservar memoria.
RecvStatus recvMessage(int fd,
                       std::string& outPayload,
                       std::uint32_t maxBytes,
                       std::string& error);

// Extrae sentencias SQL completas terminadas en ';' fuera de comillas simples.
// Actualiza `inSingleQuote` entre llamadas (reseteandola al ver '\n' o '\r' como el lexer)
// y deja en `buffer` el fragmento aun incompleto.
void extractCompleteStatements(std::string& buffer,
                               bool& inSingleQuote,
                               std::vector<std::string>& outStatements);

// Recorta espacios iniciales y finales ASCII.
std::string trimAscii(const std::string& text);

} // namespace db::net
