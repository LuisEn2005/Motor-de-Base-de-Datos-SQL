# Arquitectura

## Visión general

```text
 db_client ──┐                              ┌─────────────────────────────── db_server ───────────────────────────────┐
 db_client ──┼── TCP (tramas con longitud) ─┤ hilo de aceptación ─► un hilo por cliente (sesión)                      │
 db_client ──┘                              │                          │                                              │
                                            │   Lexer → Parser LL(1) → AST → Análisis semántico → QueryExecutor      │
                                            │                                   │ (AST decorado)         │            │
                                            │                       SQLEngine::query() const             │            │
                                            │                                          ┌─────────────────┴─────────┐  │
                                            │   estado compartido de SOLO LECTURA:     │ TableScanner (por consulta)│  │
                                            │   CatalogManager, tabla de parseo,       │ + TableIndex (B-Tree)      │  │
                                            │   TableIndexMap                          └─────────────┬─────────────┘  │
                                            └────────────────────────────────────────────────────────┼────────────────┘
                                                                                               data/tables/*.dat
```

Cada consulta atraviesa el pipeline completo dentro del hilo de su sesión. `SQLEngine::query()` es
`const`, no lanza excepciones (las convierte en una respuesta con etapa y mensaje) y no comparte
estado mutable entre llamadas.

## Almacenamiento (`src/storage`)

- **Página** de 4096 bytes con cabecera y directorio de *slots* (`Page.hpp`). Al reconstruir una
  página desde disco se validan cabecera, offsets y longitudes de cada slot; un archivo corrupto
  produce una excepción controlada, no lecturas fuera de rango.
- **RowID** de 64 bits: `PageID` en los 32 bits altos y `SlotID + 1` en los bajos (0 = inválido).
- **Tupla** serializada por `TupleSerializer`: contador de campos y, por campo, un byte de tipo
  (`0` INT, `1` FLOAT, `2` VARCHAR, `3` BOOLEAN) seguido de su contenido. Se rechazan buffers
  truncados, tipos desconocidos, booleanos distintos de 0/1 y bytes sobrantes.
- **`PageManager` / `RecordManager`**: escritura y CRUD (los usa `db_seed` y las pruebas).
- **`TableScanner`**: lector **de solo lectura por consulta**. Cada instancia abre su propio
  `std::ifstream` y mantiene como máximo una página en memoria. Además ofrece
  `readRecord(ruta, RowID)`, lectura puntual con un flujo propio. Ninguna instancia se comparte
  entre hilos, así que la lectura concurrente no necesita locks.

## Compilador SQL

| Etapa | Módulo | Notas |
|---|---|---|
| Léxico | `src/lexer` | Reconoce palabras reservadas sin distinguir mayúsculas, identificadores, enteros, decimales, cadenas, `TRUE`/`FALSE` y operadores. |
| Sintáctico | `src/parser_ll1` | Gramática LL(1) de 25 producciones con tabla de parseo predictiva. |
| AST | `src/semantic_analyzer/ast_builder.cpp` | Construye `SelectStmtNode` a partir de las producciones aplicadas. |
| Semántico | `src/semantic_analyzer` | Valida tabla, columnas y tipos contra el `CatalogManager`; verifica que los literales entren en su tipo; **decora** el AST (posición de cada columna en la tupla, valor ya convertido de cada literal) y expande `SELECT *`. |

El catálogo (`data/catalog.csv`: `table_name,column_name,data_type,is_primary_key`) se carga una
vez al arrancar y después solo se lee.

## Ejecución (`src/execution_engine`)

- **`ExpressionEvaluator`**: sin estado y sin reservas de memoria; evalúa el `WHERE` contra una
  tupla recorriendo el AST. Los enteros se comparan exactamente en 64 bits; solo cuando interviene
  un `FLOAT` se promueve a `double`. `AND`/`OR` hacen cortocircuito. Si los datos no coinciden con
  el catálogo lanza error en vez de devolver "falso" en silencio.
- **`QueryExecutor`**: se instancia por consulta. Elige el plan:
  - **Index Scan (B-Tree, disco)** cuando el `WHERE` contiene `clave_primaria = literal` (también
    dentro de cadenas de `AND`; nunca con `OR`). Busca el RowID en el árbol y lee solo esa
    tupla con `TableScanner::readRecord`; el `WHERE` completo se vuelve a evaluar.
  - **Full Table Scan (disco)** en cualquier otro caso: un `TableScanner` propio recorre las
    páginas, filtra y proyecta.
  Mide el tiempo con `steady_clock` e informa las páginas leídas.
- **Índice**: `buildTableIndexes` recorre al arrancar cada tabla con clave primaria `INT` y
  construye un **B-Tree clásico en memoria** (grado mínimo 64) de `clave → RowID`. No se persiste:
  se reconstruye en cada arranque (es un árbol B, no B+). Si la tabla tiene claves duplicadas o no
  tiene archivo, se omite el índice y se usa el recorrido completo. Una vez construido, el
  índice solo se lee.
- **`SQLEngine`**: fachada del pipeline. Modo disco: `SQLEngine(catalogo)`.

## Concurrencia y sincronización

Principio: **estado compartido inmutable + estado privado por consulta**.

| Recurso | Quién lo usa | Protección |
|---|---|---|
| `CatalogManager`, tabla de parseo LL(1), `TableIndexMap` | todos los hilos | Solo lectura después del arranque (`const`): no requiere locks. |
| Lexer, parser, AST, evaluador, `QueryResult` | un hilo | Locales a la consulta. |
| `TableScanner` / `readRecord` | un hilo | Cada consulta abre su propio `ifstream`; no hay cursores compartidos. |
| Lista de sesiones | aceptador y `stop()` | `sessionsMutex_`. |
| Socket de cada sesión | su hilo y `stop()` | `fdMutex` por sesión, para que `stop()` no use un descriptor ya cerrado y reciclado. |
| Contadores (`activeSessions_`, `totalQueries_`…), banderas de parada | varios | `std::atomic`. |
| Log por consola | varios | `logMutex_`. |

No hay locks anidados en el camino de ejecución de consultas, por lo que no hay interbloqueos
posibles entre consultas. Se verifica con `make tsan` (ThreadSanitizer) y `make asan`.

### Ciclo de vida y aislamiento de fallos

- El hilo de aceptación espera con `poll()` sobre el socket de escucha y una tubería de
  despertar, de modo que el apagado es inmediato.
- Cada cliente recibe un hilo. Si se alcanza `--max-clients`, el nuevo cliente recibe
  `ERROR Red` y se cierra su conexión; los demás no se ven afectados.
- Cada sesión atrapa toda excepción. Una consulta inválida, una desconexión brusca
  (`Ctrl+C`, `kill -9`, corte de red), una trama truncada o una cabecera de longitud desmesurada
  terminan **solo** esa sesión; su hilo se une (`join`) y sus recursos se liberan.
- `SIGPIPE` se ignora y los envíos usan `MSG_NOSIGNAL`: escribir a un cliente que ya cerró no
  mata al servidor.
- Apagado ordenado (`Ctrl+C`/`SIGTERM`): el manejador de señal solo escribe un byte en una
  tubería; el hilo principal ejecuta `stop()`, que desbloquea los `recv()` con `shutdown()`, une
  todos los hilos y cierra los sockets.

## Protocolo TCP

Trama: `[4 bytes: longitud en orden de red (big-endian)][contenido]`. La longitud permite
lectura fragmentada (TCP es un flujo, no mensajes) y separar peticiones pegadas.

- **Petición**: una sentencia SQL terminada en `;`. Máximo 64 KiB. El cliente reúne líneas hasta
  encontrar un `;` fuera de comillas simples, así que una consulta puede ocupar varias líneas.
- **Respuesta**, texto de hasta 16 MiB:

  ```text
  OK <filas> <ms>                         ERROR <etapa>
  +----+--------+                         <mensaje de diagnóstico>
  | id | nombre |
  +----+--------+
  | 1  | Ana    |
  +----+--------+
  1 fila(s) -- Plan: Full Table Scan (disco) | I/O: 29 pag | Tiempo: 1.234 ms
  ```

  `<etapa>` ∈ `Lexico`, `Sintactico`, `AST`, `Semantico`, `Ejecucion`, `Interno`, `Red`. Las
  columnas se alinean por caracteres, no por bytes, así que los acentos no desalinean la tabla.
- Los límites se comprueban **antes** de reservar memoria: una cabecera que declare gigabytes
  no provoca una reserva.
- Cobertura: lectura byte a byte, dos peticiones en un solo `send`, tramas truncadas y
  sobredimensionadas, límite de clientes, ≥ 5 clientes simultáneos y desconexiones bruscas
  (`tests/test_network.cpp`, `tests/test_integration_e5.cpp`).

## Limitaciones conocidas

- Solo `SELECT` de una tabla (sin `JOIN`, `ORDER BY`, `LIMIT` ni funciones de agregación).
- El índice es un B-Tree en memoria, solo sobre la clave primaria `INT`, reconstruido al arrancar;
  no hay índices secundarios ni persistentes.
- Los datos se leen del disco en cada consulta (no hay caché de páginas).
- El servidor es de solo lectura: los datos se cargan con `db_seed` antes de arrancarlo.
