# Arquitectura

## Visión general

```text
 db_client ──┐                              ┌─────────────────────────────── db_server ───────────────────────────────┐
 db_client ──┼── TCP (tramas con longitud) ─┤ hilo de aceptación ─► un hilo por cliente (sesión)                      │
 db_client ──┘                              │                          │                                              │
                                            │   Lexer → Parser LL(1) → AST → Análisis semántico → Ejecutor           │
                                            │                                   │ SELECT: QueryExecutor              │
                                            │                                   │ INSERT: InsertExecutor             │
                                            │                       SQLEngine::query() const                         │
                                            │                                          ┌─────────────────────────┐   │
                                            │   estado compartido:                     │ TableRegistry           │   │
                                            │   CatalogManager, tabla de parseo (RO)   │  por tabla: shared_mutex│   │
                                            │                                          │  + índice B+Tree (.idx) │   │
                                            │                                          │  + escritor (.dat)      │   │
                                            │                                          └────────────┬────────────┘   │
                                            └───────────────────────────────────────────────────────┼────────────────┘
                                                                                        data/tables/*.dat, *.idx
```

Cada consulta atraviesa el pipeline completo dentro del hilo de su sesión. `SQLEngine::query()` es
`const`, no lanza excepciones (las convierte en una respuesta con etapa y mensaje) y no comparte
estado mutable entre llamadas, salvo el estado **por tabla** de `TableRegistry`, que se protege con
el candado de esa tabla.

## Almacenamiento (`src/storage`)

- **Página** de 4096 bytes con cabecera y directorio de *slots* (`Page.hpp`). Al reconstruir una
  página desde disco se validan cabecera, offsets y longitudes de cada slot; un archivo corrupto
  produce una excepción controlada, no lecturas fuera de rango.
- **RowID** de 64 bits: `PageID` en los 32 bits altos y `SlotID + 1` en los bajos (0 = inválido).
- **Tupla** serializada por `TupleSerializer`: contador de campos y, por campo, un byte de tipo
  (`0` INT, `1` FLOAT, `2` VARCHAR, `3` BOOLEAN) seguido de su contenido. Se rechazan buffers
  truncados, tipos desconocidos, booleanos distintos de 0/1 y bytes sobrantes.
- **`DiskManager`**: lectura/escritura de páginas con dos modos de durabilidad (`Durability`):
  `Flush` (entrega al sistema operativo) y `Fsync` (además llama a `fsync` tras cada página y al
  crear el archivo sincroniza su directorio). El escritor del servidor usa `Fsync`; `db_seed` y las
  pruebas masivas usan `Flush`.
- **`PageManager` / `RecordManager`**: escritura y CRUD (los usan `db_seed`, `InsertExecutor` y las
  pruebas).
- **`TableScanner`**: lector **de solo lectura por consulta**. Cada instancia abre su propio
  `std::ifstream` y mantiene como máximo una página en memoria. Ofrece además `readRecord`
  (lectura puntual) y `readRecords` (varias filas con un solo flujo, leyendo cada página una vez).
  Ninguna instancia se comparte entre hilos.

## Compilador SQL

| Etapa | Módulo | Notas |
|---|---|---|
| Léxico | `src/lexer` | Reconoce palabras reservadas sin distinguir mayúsculas (`SELECT`, `FROM`, `WHERE`, `AND`, `OR`, `INSERT`, `INTO`, `VALUES`), identificadores, enteros, decimales, cadenas, `TRUE`/`FALSE`, operadores y paréntesis. |
| Sintáctico | `src/parser_ll1` | Gramática LL(1) de **31 producciones** con tabla de parseo predictiva. El símbolo inicial `Stmt` decide por un solo token: `SELECT` → `Query`, `INSERT` → `InsertStmt`. |
| AST | `src/semantic_analyzer/ast_builder.cpp` | `buildStatement` construye un `SelectStmtNode` o un `InsertStmtNode` a partir de las producciones aplicadas. |
| Semántico | `src/semantic_analyzer` | Valida tabla, columnas y tipos contra el `CatalogManager`; verifica que los literales entren en su tipo; **decora** el AST; expande `SELECT *`. Para `INSERT` valida cantidad de valores, tipo de cada literal (con `INT` → `FLOAT`) y que los valores sean literales. |

Producciones del `INSERT`:

```
26  Stmt       -> Query
27  Stmt       -> InsertStmt
28  InsertStmt -> INSERT INTO id VALUES ( ValueList ) ;
29  ValueList  -> Value ValueListP
30  ValueListP -> , Value ValueListP
31  ValueListP -> eps
```

El catálogo (`data/catalog.csv`: `table_name,column_name,data_type,is_primary_key`) se carga una
vez al arrancar y después solo se lee.

## Ejecución (`src/execution_engine`)

- **`ExpressionEvaluator`**: sin estado y sin reservas de memoria; evalúa el `WHERE` contra una
  tupla recorriendo el AST. Los enteros se comparan exactamente en 64 bits; solo cuando interviene
  un `FLOAT` se promueve a `double`. `AND`/`OR` hacen cortocircuito.
- **`QueryExecutor`** (`SELECT`): se instancia por consulta y toma el `shared_lock` de la tabla
  durante toda la ejecución. Elige el plan:
  - **Index Scan (B+Tree, disco)**: `clave_primaria = literal` en el `WHERE` (también en cadenas de
    `AND`; nunca bajo `OR`). Busca el RowID en el índice y lee solo esa tupla.
  - **Index Range Scan (B+Tree, disco)**: cotas `<`, `<=`, `>`, `>=` sobre la clave primaria en
    cadenas de `AND`. Un descenso hasta la hoja inicial y recorrido por la cadena de hojas; los
    RowIDs se ordenan y las filas se leen con `readRecords`, así que el resultado sale en el mismo
    orden que un recorrido completo.
  - **Full Table Scan (disco)**: cualquier otro caso.
  En todos los planes el `WHERE` completo se vuelve a evaluar sobre cada fila: el índice solo
  necesita devolver un superconjunto correcto. Mide el tiempo con `steady_clock` e informa las
  páginas leídas.
- **`InsertExecutor`** (`INSERT`): toma el `unique_lock` de la tabla y, dentro de él:
  1. descarta índice y escritor si el `.dat` cambió por fuera;
  2. construye la tupla (un `INT` en columna `FLOAT` se promueve);
  3. comprueba la clave primaria duplicada (con el índice, o con un recorrido si no hay índice);
  4. escribe la fila en disco con `fsync` y obtiene su `RowID`;
  5. inserta `(clave → RowID)` en el índice. Si el índice falla, la fila se deshace (`erase`).
  La comprobación de la clave y la inserción ocurren bajo el mismo candado, así que dos clientes que
  insertan la misma clave a la vez no pueden ganar los dos.
- **`SQLEngine`**: fachada del pipeline. Modo disco: `SQLEngine(catalogo)`. Existe un modo
  *legacy* en memoria usado por la demo de la Fase 1 (`db_engine`); no soporta `INSERT`.

## Índice B+Tree

- **`BPlusTree`** (`src/index/BPlusTree.hpp`): versión en memoria. Los nodos internos guardan solo
  separadores; todas las claves con su RowID viven en las hojas, enlazadas con `next`. Al dividir
  una hoja el separador se **copia** al padre; al dividir un nodo interno la clave del medio
  **sube**. Soporta `search`, `scanRange` y `validate`. `BTree` es un alias del mismo tipo.
  La demo de la Fase 1 y el benchmark usan esta versión.
- **`DiskBPlusTree`** (`src/index/DiskBPlusTree.hpp`): versión **persistente** que usa el servidor.
  Un archivo `.idx` de páginas de 4096 bytes:
  - página 0: cabecera (magia, versión, grado, raíz, páginas, entradas, altura, marca limpio/sucio,
    huella del `.dat`) con checksum;
  - páginas 1..n: nodos (hoja o interno) con checksum FNV-1a, serializados campo a campo en
    little-endian.
  Se lee con `pread` y se escribe con `pwrite` (sin cursor compartido), y se toma un `flock`
  exclusivo para que dos procesos no escriban el mismo índice.
  Un `INSERT` prepara en memoria todas las páginas afectadas (hoja, divisiones, raíz nueva) y
  recién entonces las escribe.
- **Protocolo de confianza:** el `.dat` es la fuente de verdad y el `.idx` es un atajo. Al arrancar,
  el índice se carga solo si (1) está marcado como limpio, (2) la huella del `.dat` guardada
  (tamaño, fecha de modificación e inodo) coincide con la actual, (3) el grado coincide y (4) pasa
  `validate()` (checksums, orden, rangos, profundidad uniforme, cadena de hojas y conteo). En
  cualquier otro caso se reconstruye recorriendo el `.dat`.
  - Primera modificación tras cargar: la cabecera pasa a *sucio* (con `fsync`).
  - Apagado ordenado (`~TableRegistry` → `checkpointAll`): se escribe la cabecera *limpia* con la
    huella actual, pero solo para índices que siguen al día con el `.dat`.
  - Caída (`kill -9`, corte de luz): queda *sucio* y el siguiente arranque lo reconstruye.
  - Si el `.dat` cambia por fuera con el servidor encendido (p. ej. `db_seed`), las consultas dejan
    de usar el índice (Full Table Scan correcto) y el siguiente `INSERT` lo reconstruye.
- Si la tabla tiene claves duplicadas, no tiene archivo o no tiene clave primaria `INT`, no hay
  índice y se usa el recorrido completo.

## Concurrencia y sincronización

Principio: **estado compartido inmutable + estado privado por consulta + un candado por tabla para
lo que sí se modifica**.

| Recurso | Quién lo usa | Protección |
|---|---|---|
| `CatalogManager`, tabla de parseo LL(1) | todos los hilos | Solo lectura después del arranque (`const`). |
| Mapa de tablas de `TableRegistry` | todos los hilos | Se fija en el constructor; buscar en él no requiere candado. |
| Índice, escritor y huella de cada tabla | `SELECT` (lee) / `INSERT` (escribe) | `std::shared_mutex` **por tabla**: `SELECT` toma `shared_lock`, `INSERT` toma `unique_lock`. |
| Lexer, parser, AST, evaluador, `QueryResult` | un hilo | Locales a la consulta. |
| `TableScanner` / `readRecord(s)` | un hilo | Cada consulta abre su propio `ifstream`; no hay cursores compartidos. |
| Archivo `.idx` | un hilo a la vez | `pread`/`pwrite` sin cursor; `unique_lock` para escribir; `flock` exclusivo entre procesos. |
| Lista de sesiones | aceptador y `stop()` | `sessionsMutex_`. |
| Socket de cada sesión | su hilo y `stop()` | `fdMutex` por sesión. |
| Contadores y banderas de parada | varios | `std::atomic`. |
| Log por consola | varios | `logMutex_`. |

Ningún hilo toma dos candados de tabla a la vez, por lo que no hay interbloqueos posibles entre
consultas. Se verifica con `make tsan` (ThreadSanitizer) y `make asan`.

### Ciclo de vida y aislamiento de fallos

- El hilo de aceptación espera con `poll()` sobre el socket de escucha y una tubería de
  despertar, de modo que el apagado es inmediato.
- Cada cliente recibe un hilo. Si se alcanza `--max-clients`, el nuevo cliente recibe
  `ERROR Red` y se cierra su conexión; los demás no se ven afectados.
- Cada sesión atrapa toda excepción. Una consulta inválida, una desconexión brusca
  (`Ctrl+C`, `kill -9`, corte de red), una trama truncada o una cabecera de longitud desmesurada
  terminan **solo** esa sesión.
- `SIGPIPE` se ignora y los envíos usan `MSG_NOSIGNAL`.
- Apagado ordenado (`Ctrl+C`/`SIGTERM`): el manejador de señal solo escribe un byte en una
  tubería; el hilo principal ejecuta `stop()`, une todos los hilos y, al destruir el motor, guarda
  los índices (`checkpoint`).

## Protocolo TCP

Trama: `[4 bytes: longitud en orden de red (big-endian)][contenido]`.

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

  Respuesta de un `INSERT` (`OK 1`, sin tabla):

  ```text
  OK 1 0.412
  1 fila insertada en 'estudiantes' (RowID: pagina 28, slot 3) -- Plan: Insert (disco) | Tiempo: 0.412 ms
  ```

  `<etapa>` ∈ `Lexico`, `Sintactico`, `AST`, `Semantico`, `Ejecucion`, `Interno`, `Red`. Las
  columnas se alinean por caracteres, no por bytes, así que los acentos no desalinean la tabla.
- Los límites se comprueban **antes** de reservar memoria.
- Cobertura: lectura byte a byte, tramas truncadas y sobredimensionadas, límite de clientes,
  ≥ 5 clientes simultáneos, desconexiones bruscas e `INSERT` visible desde otra conexión
  (`tests/test_network.cpp`, `tests/test_integration_e5.cpp`, `tests/test_insert_e8.cpp`).

## Limitaciones conocidas

- Solo `SELECT` e `INSERT` sobre una tabla (sin `UPDATE`, `DELETE`, `JOIN`, `ORDER BY`, `LIMIT` ni
  agregaciones). El `INSERT` exige todos los valores en el orden del catálogo.
- No hay transacciones ni registro de escritura previa (WAL): una caída entre escribir la fila y
  responder deja la fila guardada sin que el cliente lo sepa, y una escritura de página no es
  atómica ante un corte de energía.
- El índice cubre solo la clave primaria `INT`; no hay índices secundarios. No se decide el plan por
  costo: si hay una cota sobre la clave se usa el índice aunque el rango cubra casi toda la tabla.
- Sin `DELETE` no hay fusión ni reparto de nodos, y las páginas del índice nunca se liberan.
- No hay caché de páginas propia: se confía en la caché del sistema operativo.
- `std::shared_mutex` favorece a los lectores en Linux: con lectores continuos un `INSERT` podría
  esperar.
- Un candado por tabla: un `INSERT` bloquea los `SELECT` de esa tabla mientras dura.
- La huella del `.dat` (tamaño, fecha, inodo) detecta cambios externos, pero no es un hash del
  contenido.
- Solo POSIX (`pread`, `flock`, `poll`, `MSG_NOSIGNAL`): Linux o WSL.
