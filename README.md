# Motor de Base de Datos SQL en disco + servidor TCP concurrente

Trabajo final de **Estructuras de Datos Avanzadas** (UNSA, Ciencia de la Computación).
Servidor de base de datos relacional para sentencias `SELECT` e `INSERT`, en C++17 sin bibliotecas
externas: almacenamiento en páginas sobre disco, índice **B+Tree persistente**, compilador SQL
(lexer → parser LL(1) → AST → análisis semántico), motor de ejecución y servidor TCP multihilo
(`db_server`) con su cliente interactivo (`db_client`).

## Compilar y ejecutar

Requisitos: `g++` con C++17 y soporte de hilos, GNU Make, Linux (o WSL).

```bash
make server client seed     # compila db_server, db_client y db_seed
./db_seed                   # crea data/tables/*.dat (estudiantes, cursos, matriculas)
./db_server                 # escucha en 0.0.0.0:55432 (Ctrl+C para apagar ordenadamente)
./db_client                 # en otra terminal: REPL, consultas terminadas en ';'
```

> **Regla de oro:** ejecuta `./db_seed` siempre con el servidor **apagado**. `db_seed` borra y
> regenera los archivos `.dat`; además, vuelve a dejar los datos de prueba originales (los
> registros insertados con `INSERT` se pierden).

Opciones útiles:

| Programa | Opciones |
|---|---|
| `db_server` | `--port/-p <puerto>`, `--host <ip>`, `--catalog <ruta>`, `--max-clients <n>`, `--quiet/-q` |
| `db_client` | `[ip] [puerto]`, `--host`, `--port/-p`, `--query/-c "<sql>"` (una consulta y termina) |

Ejemplo (cada `-c` abre una conexión distinta: cliente 1 inserta, cliente 2 consulta):

```bash
./db_client -c "INSERT INTO estudiantes VALUES (1201, 20261201, 'Prueba Profe', 20, 'Sistemas', 15.5, TRUE, FALSE);"
./db_client -c "SELECT * FROM estudiantes WHERE id = 1201;"
```

La guía completa de la demostración (inserción entre clientes, persistencia, concurrencia, errores,
desconexiones) está en [`docs/demo-guia.md`](docs/demo-guia.md).

## Datos de prueba

`db_seed` es determinista (semilla fija) y genera, en `data/tables/`:

| Tabla | Filas | Páginas de 4 KiB |
|---|---|---|
| `estudiantes` | 1200 | 27 |
| `cursos` | 1000 | 14 |
| `matriculas` | 1500 | 22 |

Los archivos `.dat` y los índices `.idx` no se versionan: los `.dat` se regeneran con
`./db_seed` y los `.idx` los construye el servidor al arrancar (son un atajo; se pueden borrar).

## Lenguaje soportado

```sql
SELECT * | col [, col ...] FROM tabla [WHERE condicion] ;
INSERT INTO tabla VALUES (valor [, valor ...]) ;
```

- Condiciones: comparaciones `=  <>  <  >  <=  >=` combinadas con `AND` / `OR`.
- Tipos: `INT` (64 bits), `FLOAT`, `VARCHAR` (cadenas entre comillas simples) y `BOOLEAN` (`TRUE`/`FALSE`).
- `INT` y `FLOAT` se comparan entre sí (el `INT` se promueve a `FLOAT`); `BOOLEAN` solo admite `=` y `<>`.
- `INSERT`: los valores van en el orden de las columnas del catálogo y deben ser **literales** (no
  columnas). Un `INT` puede ir en una columna `FLOAT`. Una clave primaria duplicada se rechaza con
  `ERROR Ejecucion`. No hay `NULL`.
- Los errores se clasifican por etapa: `Lexico`, `Sintactico`, `AST`, `Semantico`, `Ejecucion`.

## Planes de ejecución

| Plan | Cuándo se usa |
|---|---|
| `Index Scan (B+Tree, disco)` | El `WHERE` contiene `clave_primaria = literal` (también dentro de cadenas de `AND`; nunca bajo `OR`). |
| `Index Range Scan (B+Tree, disco)` | El `WHERE` acota la clave primaria con `<`, `<=`, `>`, `>=` (o ambas cotas) dentro de cadenas de `AND`. Recorre la cadena de hojas. |
| `Full Table Scan (disco)` | Cualquier otro caso (`OR`, columnas sin índice, índice no disponible). |
| `Insert (disco)` | Sentencias `INSERT`. |

## Persistencia

- **Datos:** cada tabla es un archivo de páginas de 4 KiB. El escritor del servidor llama a `fsync`
  tras cada página, así que un `INSERT` confirmado sobrevive a una caída del sistema.
- **Índice:** el B+Tree vive en `data/tables/<tabla>.idx` (páginas de 4 KiB con checksum). Al apagar
  con Ctrl+C se marca como *limpio*; el siguiente arranque lo carga sin recorrer la tabla. Si el
  servidor muere de golpe o el `.dat` cambió, el índice se reconstruye desde los datos. El `.dat`
  es siempre la fuente de verdad.

## Pruebas

```bash
make test     # 124 pruebas
make asan     # las mismas con AddressSanitizer + UBSan
make tsan     # las mismas con ThreadSanitizer (detecta data races)
```

Cobertura principal: páginas y serialización (`test_page`, `test_storage`, `test_table_scanner`,
`test_disk_manager`), B+Tree en memoria y en disco (`test_bplustree_core`, `test_disk_bplustree`,
`test_btree_*`), BOOLEAN de extremo a extremo (`test_sql_boolean`), compilador de `INSERT`
(`test_insert_frontend`), ejecutor y evaluador (`test_executor`), `INSERT` entre clientes,
persistencia, concurrencia y carreras (`test_insert_e8`), protocolo y servidor (`test_network`),
batería de integración sobre ≥ 1000 filas por tabla con un oráculo independiente y ≥ 5 clientes
concurrentes (`test_integration_e5`) e índice sobre disco (`test_index_disk_e6`).

## Estructura del repositorio

```
src/lexer, src/parser_ll1, src/semantic_analyzer   compilador SQL (SELECT e INSERT)
src/storage                                        páginas, DiskManager (fsync), TableScanner
src/index                                          B+Tree en memoria y en disco, TableIndex
src/execution_engine                               ExpressionEvaluator, QueryExecutor, InsertExecutor,
                                                   TableRegistry (candados por tabla), SQLEngine
src/network                                        protocolo, TCPServer, formateador de respuestas
src/server_main.cpp, client_main.cpp, seed_main.cpp, main.cpp
tests/                                             suite propia (tests/test_framework.hpp)
docs/                                              arquitectura, guía de demo e informe
```

`make` (sin argumentos) compila además `db_engine`, la demo original de la Fase 1 (carga masiva,
visualización de splits y comparación Index Scan vs Full Table Scan en memoria) y
`make benchmark` su benchmark.

## Documentación

- [`docs/architecture.md`](docs/architecture.md): arquitectura, concurrencia, índice y protocolo.
- [`docs/demo-guia.md`](docs/demo-guia.md): comandos para la demostración.
- [`docs/informe_final.md`](docs/informe_final.md): informe final.
