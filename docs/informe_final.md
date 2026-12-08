# Informe Final: Motor SQL en Disco y Servidor Concurrente

**Proyecto:** Motor de Base de Datos SQL en Disco con Servidor TCP Multihilo  
**Lenguaje y estándar:** C++17 (`g++`, `-pthread`, sockets POSIX)  
**Fecha:** Diciembre 2026  

---

## 1. Resumen Ejecutivo

Se extendió el motor de almacenamiento e indexación B-Tree de la Fase 1 con un compilador SQL LL(1) completo (con soporte para `INT`, `FLOAT`, `VARCHAR` y `BOOLEAN`), ejecución sobre archivos paginados en disco sin estado compartido, índices B-Tree por clave primaria `INT` para lecturas puntuales y un servidor TCP concurrente multihilo (`db_server`) con cliente REPL (`db_client`).

Toda la suite de **94 pruebas automatizadas** (almacenamiento, compilador, red, batería de integración E5 contra oráculo independiente e índice B-Tree en disco E6) aprueba bajo compilación normal, **ThreadSanitizer** (`-fsanitize=thread`) y **AddressSanitizer + UBSan** (`-fsanitize=address,undefined`).

---

## 2. Arquitectura Integral Cliente-Servidor Multihilo

El sistema separa estrictamente lo compartido e inmutable de lo privado por consulta y sesión:

1. **Capa de red (`src/network/`)**: `TCPServer` crea un socket TCP con `SO_REUSEADDR`, espera conexiones con `poll()` junto a un `UniquePipe` de apagado, aplica un límite configurable de clientes (`maxClients = 64`), lanza un `std::thread` por sesión protegido con `try/catch` y limpia hilos finalizados (`reapFinishedSessions()`).
2. **Frontera red-motor**: `QueryHandler = std::function<db::sql::SQLResponse(const std::string&)>` desacopla el protocolo TCP de `SQLEngine::query(sql) const`.
3. **Compilador SQL (`src/lexer/`, `src/parser_ll1/`, `src/semantic_analyzer/`)**:
   - **Lexer**: reconoce palabras reservadas, identificadores, números (`INT`, `FLOAT`), cadenas con escapes y literales booleanos (`TRUE`/`FALSE`).
   - **Parser LL(1)**: gramática de 25 producciones sin conflictos LL(1), incluyendo `Value -> bool`.
   - **Semántico**: valida tablas/columnas contra `const CatalogManager`, verifica rango de literales numéricos y restringe `BOOLEAN` a `=` y `<>`.
4. **Evaluador y Ejecutor (`src/execution_engine/`)**:
   - `ExpressionEvaluator` evalúa el `WHERE` en postorden sin estado; compara `INT` con `INT` en `int64_t` exacto (preservando precisión por encima de $2^{53}$) y promueve a `double` solo ante un `FLOAT`.
   - `QueryExecutor` elige `Index Scan (B-Tree, disco)` cuando existe `<pk_int> = <literal>` fuera de un `OR`, o `Full Table Scan (disco)` en cualquier otro caso.

```mermaid
flowchart LR
    C["db_client (5+ hilos/terminales)"] -->|"TCP: uint32(htonl) + SQL"| A["TCPServer: accept() + 1 thread/sesion"]
    subgraph S["db_server"]
        A --> H["Hilo privado de sesion: Lexer -> LL(1) -> AST -> Semantico -> Executor"]
        I["Compartido const: CatalogManager, ParseTable, TableIndexMap (BTree)"] -.->|"solo lectura"| H
    end
    H -->|"std::ifstream propio (4096 B)"| D["Disco: data/tables/*.dat"]
```

---

## 3. Estrategia de Sincronización del Acceso a Disco

El `DiskManager` original mantiene un único `std::fstream`, por lo que dos hilos llamando `seekg` y `read` en paralelo sufrirían una condición de carrera sobre el cursor del flujo. Para resolverlo sin introducir contención de locks en lecturas:

1. **Lectura de tablas por consulta (`TableScanner`)**: cada `Full Table Scan` instancia su propio `storage::TableScanner` con un `std::ifstream` privado de solo lectura (`std::ios::binary | std::ios::in`) y mantiene como máximo **una página de 4096 bytes** en memoria a la vez.
2. **Lectura puntual indexada (`TableScanner::readRecord`)**: cuando el índice `BTree` en memoria devuelve el `RowID` físico (`PageID` + `SlotID`), `readRecord(path, rowId)` abre un `std::ifstream` local en el hilo de la consulta, lee únicamente la página de 4096 bytes correspondiente y valida cabecera y límites del slot antes de deserializar.
3. **Inmutabilidad del servidor**: `db_server` abre las tablas en solo lectura (no se ejecuta `db_seed` con el servidor encendido). `CatalogManager`, `ll1::ParseTable` y `TableIndexMap` se construyen antes de aceptar clientes y son `const`.
4. **Protección donde sí hay estado mutable**:
   - `sessionsMutex_` protege el registro de sesiones activas y el conteo contra `maxClients`.
   - `fdMutex` por sesión serializa `::shutdown(fd, SHUT_RDWR)` (en `stop()`) frente a `sock.reset()` / `::close(fd)` (al terminar el hilo de sesión), evitando el uso concurrente o cierre prematuro de descriptores.
   - `logMutex_` serializa la salida de log y contadores globales usan `std::atomic`.

---

## 4. Descripción del Protocolo TCP

Cada mensaje viaja encapsulado con una cabecera de **4 bytes sin signo en orden de red** (`htonl`/`ntohl`) seguida del cuerpo UTF-8:

| Mensaje | Dirección | Formato del cuerpo | Límite |
|---|---|---|---|
| Petición | Cliente $\to$ Servidor | Texto SQL terminado en `;` | `64 KiB` (`kMaxRequestBytes`) |
| Éxito | Servidor $\to$ Cliente | `OK <filas> <ms>\n<tabla ASCII + resumen>` | `16 MiB` (`kMaxResponseBytes`) |
| Error | Servidor $\to$ Cliente | `ERROR <etapa>\n<diagnóstico>` | `16 MiB` |

Decisiones clave de robustez:
- **Framing exacto (`readExact` / `writeAll`)**: bucles ante lecturas/escrituras parciales y reintento ante `EINTR`.
- **Validación temprana de tamaño**: si la longitud recibida supera `64 KiB` (servidor) o `16 MiB` (cliente), se rechaza **antes** de reservar memoria (`RecvStatus::TooLarge`) y se cierra la sesión hostil.
- **Resiliencia a desconexiones**: `send(..., MSG_NOSIGNAL)` e ignorar `SIGPIPE` evitan que un `Ctrl+C` en un cliente aborte el proceso del servidor.
- **REPL multilínea en `db_client`**: acumula líneas y solo dispara el envío al detectar `;` fuera de comillas simples (`'Luis; Perez'` no divide la consulta).

---

## 5. Datos de Prueba, Compilación y Resultados

### Datos generados (`./db_seed`, semilla fija `20261203`)

- `estudiantes` (`data/tables/estudiantes.dat`): **1200 filas**, **27 páginas** de 4096 B (incluye enteros $> 2^{53}$ como `9007199254740993`, `INT64_MAX/MIN`, cadenas con `;`, UTF-8, `0.0` y las 4 combinaciones de `BOOLEAN`).
- `cursos` (`data/tables/cursos.dat`): **1000 filas**, **14 páginas** (PK `codigo`).
- `matriculas` (`data/tables/matriculas.dat`): **1500 filas**, **22 páginas** (PK `id`).

### Instrucciones de compilación y pruebas

```bash
make clean
make all server client seed
./db_seed
make test
make tsan
make asan
```

### Resultados observados

| Verificación | Alcance | Resultado |
|---|---|---|
| `make test` | 94 pruebas (Storage, B-Tree, Boolean, Executor, Network, E5 Oracle, E6 Index) | **94/94 aprobadas** |
| `make tsan` (`-fsanitize=thread -g -O1`) | Las 94 pruebas incluyendo concurrencia TCP y 8 hilos sobre disco | **94/94 aprobadas, 0 data races** |
| `make asan` (`-fsanitize=address,undefined -g -O1`) | Las 94 pruebas incluyendo red hostil y 150 conexiones consecutivas | **94/94 aprobadas, 0 fugas / UB** |
| Prueba en vivo (`db_server` + 5 `db_client`) | 5 clientes simultáneos, cliente asesinado con `SIGKILL`, `SIGINT` al servidor | **OK (respuestas íntegras, apagado limpio)** |
| Index Scan vs SeqScan (`id = 500`) | Búsqueda por PK `INT` en `estudiantes` (1200 filas) | **Paridad exacta**; I/O reducido de 27 págs a búsqueda en árbol + 1 página |

---

## 6. Capturas de Ejecución Concurrente

*(Al exportar este informe a PDF para entrega, insertar aquí las capturas de pantalla de la terminal con `db_server` y las 5 instancias de `db_client` corriendo en paralelo).*

Registro textual reproducido en el entorno de validación:

```text
$ ./db_seed
estudiantes: 1200 filas, 27 paginas -> data/tables/estudiantes.dat
cursos: 1000 filas, 14 paginas -> data/tables/cursos.dat
matriculas: 1500 filas, 22 paginas -> data/tables/matriculas.dat

$ ./db_server --port 55432
db_server escuchando en 0.0.0.0:55432 | catalogo: data/catalog.csv (10 tablas) | indices B-Tree: 3 | max_clients: 64
Presione Ctrl+C para apagar ordenadamente.

$ ./db_client 127.0.0.1 55432
sql> SELECT id, nombre, promedio FROM estudiantes WHERE id = 1;
OK 1 0.128
+----+------------+----------+
| id | nombre     | promedio |
+----+------------+----------+
| 1  | Ana Quispe | 18.75    |
+----+------------+----------+
1 fila(s) -- Plan: Index Scan (B-Tree, disco) | I/O: 2 pag | Tiempo: 0.128 ms
```

---

## 7. Limitaciones Conocidas

1. **Servidor de solo lectura**: no soporta `INSERT`, `UPDATE` ni `DELETE` en tiempo de ejecución; las tablas se pueblan offline con `db_seed`.
2. **Gramática LL(1)**: solo admite consultas `SELECT` sobre una única tabla, predicados con la forma `columna operador valor`, sin paréntesis en `WHERE`, sin `JOIN` ni agregaciones (`COUNT`, `ORDER BY`).
3. **Índices en memoria y solo igualdad por PK `INT`**: el `BTree` de disco se reconstruye en RAM al arrancar `db_server` (no se persiste como archivo de índice separado) y acelera condiciones `<pk_int> = <literal>` fuera de un `OR`; las búsquedas por rango (`<`, `<=`, `>`, `>=`) ejecutan `Full Table Scan (disco)` porque el `BTree` clásico de Fase 1 no enlaza hojas como un B+Tree.
4. **Reutilización de `RowID` en Fase 1**: `PageManager` (usado en carga offline) reutiliza el `SlotID` de un registro borrado en la última página; esto no afecta al servidor concurrente al ser de solo lectura.
5. **Plataforma**: `TCPServer` y `db_client` utilizan sockets POSIX (`poll`, `MSG_NOSIGNAL`, `sigaction`), orientados a Linux o WSL.
