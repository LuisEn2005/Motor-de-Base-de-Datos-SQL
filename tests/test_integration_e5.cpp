#include "test_framework.hpp"

#include "execution_engine/SQLEngine.hpp"
#include "network/Protocol.hpp"
#include "network/Socket.hpp"
#include "network/TCPServer.hpp"
#include "storage/RecordManager.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <array>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

// Pruebas de la etapa E5: bateria obligatoria completa sobre >= 1000 filas por tabla,
// oraculo independiente (sin usar ExpressionEvaluator), >= 5 clientes concurrentes,
// desconexion brusca en resultados grandes, red hostil y estabilidad de descriptores.

namespace {

struct EstudianteRow {
    std::int64_t id;
    std::int64_t codigo;
    std::string  nombre;
    std::int64_t edad;
    std::string  carrera;
    double       promedio;
    bool         activo;
    bool         becado;
};

struct CursoRow {
    std::int64_t codigo;
    std::string  titulo;
    std::int64_t creditos;
    double       costo;
    bool         vigente;
    bool         electivo;
};

struct MatriculaRow {
    std::int64_t id;
    std::int64_t idEstudiante;
    std::int64_t codigoCurso;
    double       nota;
    std::string  semestre;
    bool         aprobado;
    bool         convalidado;
};

std::string oracleFormatDouble(double v) {
    char buf[64];
    const auto res = std::to_chars(buf, buf + sizeof(buf), v);
    std::string s(buf, res.ptr);
    if (s.find_first_of(".en") == std::string::npos) {
        s += ".0";
    }
    return s;
}

std::string oracleFormatBool(bool v) {
    return v ? "true" : "false";
}

// Parsea las celdas de la tabla ASCII devuelta en una respuesta "OK <filas> <ms>\n...".
struct ParsedWireTable {
    bool ok = false;
    std::size_t reportedRows = 0;
    std::vector<std::string> headers;
    std::vector<std::vector<std::string>> rows;
};

std::vector<std::string> splitTableLine(const std::string& line) {
    std::vector<std::string> cells;
    // Formato: "| val1 | val2 |"
    std::size_t pos = 1; // salta '|' inicial
    while (pos < line.size()) {
        const std::size_t next = line.find('|', pos);
        if (next == std::string::npos) {
            break;
        }
        std::string cell = line.substr(pos, next - pos);
        if (!cell.empty() && cell.front() == ' ') {
            cell.erase(cell.begin());
        }
        if (!cell.empty() && cell.back() == ' ') {
            cell.pop_back();
        }
        // Recortar relleno derecho de setw manteniendo espacios reales si hubo?
        // Nota: las cadenas generadas en las pruebas no terminan en espacio.
        while (!cell.empty() && cell.back() == ' ') {
            cell.pop_back();
        }
        cells.push_back(std::move(cell));
        pos = next + 1;
    }
    return cells;
}

ParsedWireTable parseOkTable(const std::string& wire) {
    ParsedWireTable parsed;
    std::istringstream in(wire);
    std::string firstLine;
    if (!std::getline(in, firstLine) || firstLine.rfind("OK ", 0) != 0) {
        return parsed;
    }
    parsed.ok = true;
    {
        std::istringstream hdr(firstLine.substr(3));
        hdr >> parsed.reportedRows;
    }

    std::string line;
    bool headerSeen = false;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] != '|') {
            continue;
        }
        auto cells = splitTableLine(line);
        if (!headerSeen) {
            parsed.headers = std::move(cells);
            headerSeen = true;
        } else {
            parsed.rows.push_back(std::move(cells));
        }
    }
    return parsed;
}

// Quita el campo variable de milisegundos para comparar respuestas concurrentes vs secuenciales.
std::string stripElapsedTime(const std::string& wire) {
    std::string out = wire;
    if (out.rfind("OK ", 0) == 0) {
        const std::size_t nl = out.find('\n');
        const std::size_t sp2 = out.find(' ', 3);
        if (sp2 != std::string::npos && (nl == std::string::npos || sp2 < nl)) {
            out.replace(sp2 + 1, (nl == std::string::npos ? out.size() : nl) - (sp2 + 1), "<MS>");
        }
    }
    const std::size_t tpos = out.rfind("| Tiempo: ");
    if (tpos != std::string::npos) {
        const std::size_t nl = out.find('\n', tpos);
        out.replace(tpos, (nl == std::string::npos ? out.size() : nl) - tpos, "| Tiempo: <MS>");
    }
    return out;
}

db::net::UniqueSocket connectLoopbackE5(std::uint16_t port) {
    db::net::UniqueSocket sock(::socket(AF_INET, SOCK_STREAM, 0));
    if (!sock.valid()) {
        return {};
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(sock.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        return {};
    }
    return sock;
}

std::string queryOverTcp(int fd, const std::string& sql) {
    std::string err, reply;
    EXPECT_TRUE(db::net::sendMessage(fd, sql, db::net::kMaxRequestBytes, err));
    EXPECT_EQ(static_cast<int>(db::net::recvMessage(fd, reply, db::net::kMaxResponseBytes, err)),
              static_cast<int>(db::net::RecvStatus::Ok));
    return reply;
}

std::size_t countOpenFds() {
    std::error_code ec;
    std::size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd", ec)) {
        (void)entry;
        ++count;
    }
    return count;
}

struct E5Dataset {
    std::filesystem::path dir;
    sem::CatalogManager catalog;
    std::vector<EstudianteRow> estudiantes;
    std::vector<CursoRow> cursos;
    std::vector<MatriculaRow> matriculas;

    E5Dataset() {
        static std::atomic<int> counter{0};
        dir = std::filesystem::temp_directory_path() /
              ("db_e5_int_" + std::to_string(counter++) + "_" + std::to_string(std::rand()));
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);

        const std::string schema =
            "table_name,column_name,data_type,is_primary_key\n"
            "estudiantes,id,INT,true\n"
            "estudiantes,codigo,INT,false\n"
            "estudiantes,nombre,VARCHAR,false\n"
            "estudiantes,edad,INT,false\n"
            "estudiantes,carrera,VARCHAR,false\n"
            "estudiantes,promedio,FLOAT,false\n"
            "estudiantes,activo,BOOLEAN,false\n"
            "estudiantes,becado,BOOLEAN,false\n"
            "cursos,codigo,INT,true\n"
            "cursos,titulo,VARCHAR,false\n"
            "cursos,creditos,INT,false\n"
            "cursos,costo,FLOAT,false\n"
            "cursos,vigente,BOOLEAN,false\n"
            "cursos,electivo,BOOLEAN,false\n"
            "matriculas,id,INT,true\n"
            "matriculas,id_estudiante,INT,false\n"
            "matriculas,codigo_curso,INT,false\n"
            "matriculas,nota,FLOAT,false\n"
            "matriculas,semestre,VARCHAR,false\n"
            "matriculas,aprobado,BOOLEAN,false\n"
            "matriculas,convalidado,BOOLEAN,false\n";

        std::string err;
        if (!catalog.loadFromString(schema, err, dir.string())) {
            throw std::runtime_error("catalogo E5 invalido: " + err);
        }

        std::mt19937_64 rng(20261206ULL);
        const std::array<const char*, 5> carreras = {
            "Ciencia de la Computacion", "Derecho", "Ingenieria de Software",
            "Matematica", "Sistemas"};
        const std::array<const char*, 4> semestres = {"2025-1", "2025-2", "2026-1", "2026-2"};

        // 1200 estudiantes con casos limite conocidos
        estudiantes.reserve(1200);
        estudiantes.push_back({1, 9007199254740992LL, "Ana Quispe", 18, "Ciencia de la Computacion", 18.75, true, true});
        estudiantes.push_back({2, 9007199254740993LL, "Luis; Perez", 17, "Derecho", 0.0, false, true});
        estudiantes.push_back({3, 9007199254740994LL, "Maria Nanez", 25, "Sistemas", 20.0, true, false});
        for (std::size_t i = 4; i <= 1200; ++i) {
            const auto id = static_cast<std::int64_t>(i);
            const auto codigo = std::int64_t{20260000} + id;
            const std::string nombre = "Estudiante_" + std::to_string(i);
            const auto edad = static_cast<std::int64_t>(16 + (rng() % 18));
            const std::string carrera = carreras[rng() % carreras.size()];
            const double promedio = static_cast<double>(800 + (rng() % 1201)) / 100.0;
            const bool activo = (rng() % 2) == 1;
            const bool becado = (rng() % 2) == 1;
            estudiantes.push_back({id, codigo, nombre, edad, carrera, promedio, activo, becado});
        }

        // 1000 cursos
        cursos.reserve(1000);
        for (std::size_t i = 0; i < 1000; ++i) {
            const auto codigo = static_cast<std::int64_t>(101 + i);
            const std::string titulo = "Curso_" + std::to_string(codigo);
            const auto creditos = static_cast<std::int64_t>(1 + (rng() % 6));
            const double costo = static_cast<double>(10000 + (rng() % 90000)) / 100.0;
            const bool vigente = (rng() % 2) == 1;
            const bool electivo = (rng() % 2) == 1;
            cursos.push_back({codigo, titulo, creditos, costo, vigente, electivo});
        }

        // 1200 matriculas
        matriculas.reserve(1200);
        for (std::size_t i = 1; i <= 1200; ++i) {
            const auto id = static_cast<std::int64_t>(i);
            const auto idEst = static_cast<std::int64_t>(1 + (rng() % estudiantes.size()));
            const auto codCur = static_cast<std::int64_t>(101 + (rng() % cursos.size()));
            const double nota = static_cast<double>(rng() % 2001) / 100.0;
            const std::string sem = semestres[rng() % semestres.size()];
            const bool aprobado = nota >= 10.5;
            const bool convalidado = aprobado && ((rng() % 3) == 0);
            matriculas.push_back({id, idEst, codCur, nota, sem, aprobado, convalidado});
        }

        {
            storage::RecordManager rm((dir / "estudiantes.dat").string());
            for (const auto& e : estudiantes) {
                rm.insert(storage::Tuple{e.id, e.codigo, e.nombre, e.edad, e.carrera,
                                         e.promedio, e.activo, e.becado});
            }
        }
        {
            storage::RecordManager rm((dir / "cursos.dat").string());
            for (const auto& c : cursos) {
                rm.insert(storage::Tuple{c.codigo, c.titulo, c.creditos, c.costo,
                                         c.vigente, c.electivo});
            }
        }
        {
            storage::RecordManager rm((dir / "matriculas.dat").string());
            for (const auto& m : matriculas) {
                rm.insert(storage::Tuple{m.id, m.idEstudiante, m.codigoCurso, m.nota,
                                         m.semestre, m.aprobado, m.convalidado});
            }
        }
    }

    ~E5Dataset() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

} // namespace

TEST_CASE(e5_mandatory_battery_matches_independent_oracle_over_tcp) {
    E5Dataset data;
    const db::sql::SQLEngine engine(data.catalog);

    db::net::ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.maxClients = 16;
    cfg.verbose = false;

    db::net::TCPServer server(
        [&engine](const std::string& sql) { return engine.query(sql); },
        cfg);

    std::string err;
    EXPECT_TRUE(server.start(err));

    auto client = connectLoopbackE5(server.port());
    EXPECT_TRUE(client.valid());

    // 1. Proyeccion completa (>= 1000 filas, todas las columnas en orden)
    {
        const auto wire = queryOverTcp(client.get(), "SELECT * FROM estudiantes;");
        const auto tbl = parseOkTable(wire);
        EXPECT_TRUE(tbl.ok);
        EXPECT_EQ(tbl.reportedRows, data.estudiantes.size());
        EXPECT_EQ(tbl.rows.size(), data.estudiantes.size());
        EXPECT_EQ(tbl.headers.size(), 8U);
        const std::vector<std::string> expHeaders = {
            "id", "codigo", "nombre", "edad", "carrera", "promedio", "activo", "becado"};
        for (std::size_t h = 0; h < expHeaders.size(); ++h) {
            EXPECT_EQ(tbl.headers[h], expHeaders[h]);
        }
        for (std::size_t i = 0; i < data.estudiantes.size(); ++i) {
            const auto& e = data.estudiantes[i];
            EXPECT_EQ(tbl.rows[i][0], std::to_string(e.id));
            EXPECT_EQ(tbl.rows[i][1], std::to_string(e.codigo));
            EXPECT_EQ(tbl.rows[i][2], e.nombre);
            EXPECT_EQ(tbl.rows[i][3], std::to_string(e.edad));
            EXPECT_EQ(tbl.rows[i][4], e.carrera);
            EXPECT_EQ(tbl.rows[i][5], oracleFormatDouble(e.promedio));
            EXPECT_EQ(tbl.rows[i][6], oracleFormatBool(e.activo));
            EXPECT_EQ(tbl.rows[i][7], oracleFormatBool(e.becado));
        }
    }

    // 2. Proyeccion parcial
    {
        const auto wire = queryOverTcp(client.get(), "SELECT nombre, promedio FROM estudiantes;");
        const auto tbl = parseOkTable(wire);
        EXPECT_TRUE(tbl.ok);
        EXPECT_EQ(tbl.headers.size(), 2U);
        EXPECT_EQ(tbl.headers[0], std::string("nombre"));
        EXPECT_EQ(tbl.headers[1], std::string("promedio"));
        EXPECT_EQ(tbl.rows.size(), data.estudiantes.size());
        for (std::size_t i = 0; i < data.estudiantes.size(); ++i) {
            EXPECT_EQ(tbl.rows[i][0], data.estudiantes[i].nombre);
            EXPECT_EQ(tbl.rows[i][1], oracleFormatDouble(data.estudiantes[i].promedio));
        }
    }

    // 3. Filtro compuesto contra oraculo independiente (E1 + E3 + E4)
    {
        const auto wire = queryOverTcp(
            client.get(), "SELECT id FROM estudiantes WHERE edad >= 18 AND becado = TRUE;");
        const auto tbl = parseOkTable(wire);
        EXPECT_TRUE(tbl.ok);
        std::vector<std::string> expectedIds;
        for (const auto& e : data.estudiantes) {
            if (e.edad >= 18 && e.becado) {
                expectedIds.push_back(std::to_string(e.id));
            }
        }
        EXPECT_EQ(tbl.rows.size(), expectedIds.size());
        for (std::size_t i = 0; i < expectedIds.size(); ++i) {
            EXPECT_EQ(tbl.rows[i][0], expectedIds[i]);
        }
    }

    // 4. Los seis operadores (=, <>, <, <=, >, >=) sobre tipos compatibles + precedencia AND > OR
    {
        // 4a. INT > 2^53 exacto (>)
        const auto wIntGt = queryOverTcp(
            client.get(), "SELECT id FROM estudiantes WHERE codigo > 9007199254740992;");
        const auto tIntGt = parseOkTable(wIntGt);
        EXPECT_TRUE(tIntGt.ok);
        std::vector<std::string> expIntGt;
        for (const auto& e : data.estudiantes) {
            if (e.codigo > 9007199254740992LL) {
                expIntGt.push_back(std::to_string(e.id));
            }
        }
        EXPECT_EQ(tIntGt.rows.size(), expIntGt.size());
        for (std::size_t i = 0; i < expIntGt.size(); ++i) {
            EXPECT_EQ(tIntGt.rows[i][0], expIntGt[i]);
        }

        // 4b. VARCHAR (= y <) + FLOAT (<=) + INT (<>) + precedencia AND sobre OR
        const auto wMixed = queryOverTcp(
            client.get(),
            "SELECT id FROM estudiantes WHERE nombre = 'Luis; Perez' OR "
            "carrera < 'E' AND promedio <= 15.0 AND edad <> 20;");
        const auto tMixed = parseOkTable(wMixed);
        EXPECT_TRUE(tMixed.ok);
        std::vector<std::string> expMixed;
        for (const auto& e : data.estudiantes) {
            const bool cond = (e.nombre == "Luis; Perez") ||
                              (e.carrera < "E" && e.promedio <= 15.0 && e.edad != 20);
            if (cond) {
                expMixed.push_back(std::to_string(e.id));
            }
        }
        EXPECT_EQ(tMixed.rows.size(), expMixed.size());
        for (std::size_t i = 0; i < expMixed.size(); ++i) {
            EXPECT_EQ(tMixed.rows[i][0], expMixed[i]);
        }

        // 4c. BOOLEAN con <> y rechazo semantico de <
        const auto wBoolNeq = queryOverTcp(
            client.get(), "SELECT id FROM estudiantes WHERE activo <> TRUE AND id <= 5;");
        const auto tBoolNeq = parseOkTable(wBoolNeq);
        EXPECT_TRUE(tBoolNeq.ok);
        std::vector<std::string> expBoolNeq;
        for (const auto& e : data.estudiantes) {
            if (!e.activo && e.id <= 5) {
                expBoolNeq.push_back(std::to_string(e.id));
            }
        }
        EXPECT_EQ(tBoolNeq.rows.size(), expBoolNeq.size());
        for (std::size_t i = 0; i < expBoolNeq.size(); ++i) {
            EXPECT_EQ(tBoolNeq.rows[i][0], expBoolNeq[i]);
        }

        const auto wBadBool = queryOverTcp(
            client.get(), "SELECT id FROM estudiantes WHERE activo < TRUE;");
        EXPECT_TRUE(wBadBool.rfind("ERROR Semantico", 0) == 0);
    }

    // 5. Sin coincidencias + los 3 errores + verificacion de que la conexion sigue viva
    {
        const auto wZero = queryOverTcp(client.get(), "SELECT * FROM estudiantes WHERE id < 0;");
        const auto tZero = parseOkTable(wZero);
        EXPECT_TRUE(tZero.ok);
        EXPECT_EQ(tZero.reportedRows, 0U);
        EXPECT_EQ(tZero.rows.size(), 0U);

        EXPECT_TRUE(queryOverTcp(client.get(), "SELECT @ FROM estudiantes;")
                        .rfind("ERROR Lexico", 0) == 0);
        EXPECT_TRUE(queryOverTcp(client.get(), "SELECT FROM estudiantes;")
                        .rfind("ERROR Sintactico", 0) == 0);
        EXPECT_TRUE(queryOverTcp(client.get(), "SELECT fantasma FROM estudiantes;")
                        .rfind("ERROR Semantico", 0) == 0);

        const auto wAfter = queryOverTcp(client.get(), "SELECT id, nombre FROM estudiantes WHERE id = 1;");
        const auto tAfter = parseOkTable(wAfter);
        EXPECT_TRUE(tAfter.ok);
        EXPECT_EQ(tAfter.rows.size(), 1U);
        EXPECT_EQ(tAfter.rows[0][1], std::string("Ana Quispe"));
    }

    server.stop();
}

TEST_CASE(e5_concurrent_clients_match_sequential_and_survive_abrupt_disconnects) {
    E5Dataset data;
    const db::sql::SQLEngine engine(data.catalog);

    db::net::ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.maxClients = 32;
    cfg.verbose = false;

    db::net::TCPServer server(
        [&engine](const std::string& sql) { return engine.query(sql); },
        cfg);

    std::string err;
    EXPECT_TRUE(server.start(err));

    const std::vector<std::string> workload = {
        "SELECT * FROM estudiantes;",
        "SELECT codigo, titulo FROM cursos WHERE vigente = TRUE AND creditos >= 4;",
        "SELECT * FROM cursos;",
        "SELECT id, nota FROM matriculas WHERE aprobado = TRUE AND nota >= 15.0;",
        "SELECT * FROM matriculas;",
        "SELECT * FROM estudiantes WHERE id < 0;",
        "SELECT @ FROM estudiantes;",
        "SELECT FROM cursos;",
        "SELECT fantasma FROM matriculas;",
    };

    // Respuestas secuenciales de referencia (excluyendo el tiempo de ejecucion)
    std::vector<std::string> sequentialBaseline;
    {
        auto seqClient = connectLoopbackE5(server.port());
        EXPECT_TRUE(seqClient.valid());
        for (const auto& sql : workload) {
            sequentialBaseline.push_back(stripElapsedTime(queryOverTcp(seqClient.get(), sql)));
        }
    }
    EXPECT_TRUE(sequentialBaseline[0].rfind("OK 1200 <MS>", 0) == 0);
    EXPECT_TRUE(sequentialBaseline[2].rfind("OK 1000 <MS>", 0) == 0);
    EXPECT_TRUE(sequentialBaseline[4].rfind("OK 1200 <MS>", 0) == 0);

    // 6 clientes concurrentes + 1 cliente que corta a mitad de un resultado grande + red hostil
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;

    for (int c = 0; c < 6; ++c) {
        threads.emplace_back([&, c]() {
            auto sock = connectLoopbackE5(server.port());
            if (!sock.valid()) {
                ++failures;
                return;
            }
            for (int round = 0; round < 3; ++round) {
                for (std::size_t q = 0; q < workload.size(); ++q) {
                    const std::size_t idx = (q + static_cast<std::size_t>(c)) % workload.size();
                    std::string ioErr, reply;
                    if (!db::net::sendMessage(sock.get(), workload[idx], db::net::kMaxRequestBytes, ioErr) ||
                        db::net::recvMessage(sock.get(), reply, db::net::kMaxResponseBytes, ioErr) !=
                            db::net::RecvStatus::Ok) {
                        ++failures;
                        return;
                    }
                    if (stripElapsedTime(reply) != sequentialBaseline[idx]) {
                        ++failures;
                        return;
                    }
                }
            }
        });
    }

    // Cliente que pide una tabla grande (1200 filas) y se cierra abruptamente a mitad de lectura
    threads.emplace_back([&]() {
        for (int k = 0; k < 3; ++k) {
            auto sock = connectLoopbackE5(server.port());
            if (!sock.valid()) {
                ++failures;
                return;
            }
            std::string ioErr;
            if (!db::net::sendMessage(sock.get(), "SELECT * FROM estudiantes;", db::net::kMaxRequestBytes, ioErr)) {
                ++failures;
                return;
            }
            char partial[16];
            const ssize_t n = ::recv(sock.get(), partial, sizeof(partial), 0);
            if (n <= 0) {
                ++failures;
                return;
            }
            sock.reset(); // Simulacion de Ctrl+C mientras recibe un resultado grande
        }
    });

    // Cliente hostil: bytes sueltos y longitud gigante
    threads.emplace_back([&]() {
        auto hostile = connectLoopbackE5(server.port());
        if (!hostile.valid()) {
            ++failures;
            return;
        }
        const std::uint32_t hugeLen = htonl(0x7FFFFFFFu);
        std::string ioErr;
        db::net::writeAll(hostile.get(), &hugeLen, sizeof(hugeLen), ioErr);
    });

    for (auto& th : threads) {
        th.join();
    }
    EXPECT_EQ(failures.load(), 0);

    // Estabilidad de recursos: 150 conexiones/desconexiones consecutivas sin fuga de FDs ni hilos
    {
        auto warmup = connectLoopbackE5(server.port());
        EXPECT_TRUE(warmup.valid());
        queryOverTcp(warmup.get(), "SELECT id FROM estudiantes WHERE id = 1;");
    }
    for (int attempt = 0; attempt < 50 && server.activeSessions() > 0; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_EQ(server.reapAndCountSessions(), 0U);
    const std::size_t fdsBefore = countOpenFds();

    for (int i = 0; i < 150; ++i) {
        auto s = connectLoopbackE5(server.port());
        EXPECT_TRUE(s.valid());
        const auto r = queryOverTcp(s.get(), "SELECT id FROM estudiantes WHERE id = 1;");
        EXPECT_TRUE(r.rfind("OK 1 ", 0) == 0);
    }
    for (int attempt = 0; attempt < 50 && server.activeSessions() > 0; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_EQ(server.reapAndCountSessions(), 0U);
    const std::size_t fdsAfter = countOpenFds();
    EXPECT_TRUE(fdsAfter <= fdsBefore + 1);

    server.stop();
}
