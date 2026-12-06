# Motor de Base de Datos SQL en disco + servidor TCP concurrente

Trabajo final de **Estructuras de Datos Avanzadas** (UNSA, Ciencia de la Computación).
Servidor de base de datos relacional para sentencias `SELECT`, en C++17 sin bibliotecas externas:
almacenamiento en páginas sobre disco, compilador SQL (lexer → parser LL(1) → AST → análisis
semántico), motor de ejecución con índice B-Tree y servidor TCP multihilo (`db_server`) con su
cliente interactivo (`db_client`).

## Compilar y ejecutar

Requisitos: `g++` con C++17 y soporte de hilos, GNU Make, Linux.

```bash
make server client seed     # compila db_server, db_client y db_seed
./db_seed                   # crea data/tables/*.dat (estudiantes, cursos, matriculas)
./db_server                 # escucha en 0.0.0.0:55432 (Ctrl+C para apagar)
./db_client                 # en otra terminal: REPL, consultas terminadas en ';'
```

Opciones útiles:

| Programa | Opciones |
|---|---|
| `db_server` | `--port/-p <puerto>`, `--host <ip>`, `--catalog <ruta>`, `--max-clients <n>`, `--quiet/-q` |
| `db_client` | `[ip] [puerto]`, `--host`, `--port/-p`, `--query/-c "<sql>"` (una consulta y termina) |

Ejemplo:

```bash
./db_client -c "SELECT nombre, promedio FROM estudiantes WHERE promedio >= 19.5 AND activo = TRUE;"
```

La guía completa de la demostración (concurrencia, errores, desconexiones) está en
[`docs/demo-guia.md`](docs/demo-guia.md).

## Datos de prueba

`db_seed` es determinista (semilla fija) y genera, en `data/tables/`:

| Tabla | Filas | Páginas de 4 KiB |
|---|---|---|
| `estudiantes` | 1200 | 29 |
| `cursos` | 1000 | 15 |
| `matriculas` | 1500 | 22 |

`data/catalog.csv` declara además otras tablas (`usuarios`, `productos`, …) que **no tienen archivo**:
consultarlas devuelve un error de etapa `Ejecucion` sin afectar al servidor (el servidor avisa de
ellas al arrancar). Los archivos `.dat` no se versionan; se regeneran con `./db_seed`.

## Lenguaje soportado

```sql
SELECT * | col [, col ...] FROM tabla [WHERE condicion] ;
```

- Condiciones: comparaciones `=  <>  <  >  <=  >=` combinadas con `AND` / `OR`.
- Tipos: `INT` (64 bits), `FLOAT`, `VARCHAR` (cadenas entre comillas simples) y `BOOLEAN` (`TRUE`/`FALSE`).
- `INT` y `FLOAT` se comparan entre sí (el `INT` se promueve a `FLOAT`); `BOOLEAN` solo admite `=` y `<>`.
- Los errores se clasifican por etapa: `Lexico`, `Sintactico`, `AST`, `Semantico`, `Ejecucion`.

## Pruebas

```bash
make test     # 94 pruebas
make asan     # las mismas con AddressSanitizer + UBSan
make tsan     # las mismas con ThreadSanitizer (detecta data races)
```

Cobertura principal: formato de páginas y serialización (`test_page`, `test_storage`,
`test_table_scanner`), BOOLEAN de extremo a extremo (`test_sql_boolean`), ejecutor y evaluador
(`test_executor`), protocolo y servidor (`test_network`), batería de integración sobre ≥ 1000 filas
por tabla con un oráculo independiente y ≥ 5 clientes concurrentes (`test_integration_e5`) e
índice B-Tree sobre disco (`test_index_disk_e6`).

## Estructura del repositorio

```
src/lexer, src/parser_ll1, src/semantic_analyzer   compilador SQL
src/storage                                        páginas, registros, TableScanner (Fase 1 + E2)
src/index                                          B-Tree e índices por clave primaria INT
src/execution_engine                               ExpressionEvaluator, QueryExecutor, SQLEngine
src/network                                        protocolo, TCPServer, formateador de respuestas
src/server_main.cpp, client_main.cpp, seed_main.cpp, main.cpp
tests/                                             suite propia (tests/test_framework.hpp)
docs/                                              arquitectura, guía de demo e informe
```

`make` (sin argumentos) compila además `db_engine`, la demo original de la Fase 1 (carga masiva,
visualización de splits y comparación Index Scan vs Full Table Scan en memoria) y
`make benchmark` su benchmark.

## Documentación

- [`docs/architecture.md`](docs/architecture.md): arquitectura, concurrencia y protocolo.
- [`docs/demo-guia.md`](docs/demo-guia.md): comandos para la demostración.
