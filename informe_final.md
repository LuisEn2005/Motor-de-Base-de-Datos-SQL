# Informe Final: Motor SQL en Disco y Servidor Concurrente

**Proyecto:** Motor de Base de Datos SQL en Disco con Índice B+Tree Persistente y Servidor TCP Multihilo  
**Lenguaje y estándar:** C++17 (`g++`, `-pthread`, sockets POSIX)  
**Fecha:** Diciembre 2026  

---

## 1. Resumen Ejecutivo

Se extendió el motor de almacenamiento e indexación de la Fase 1 con un compilador SQL LL(1) completo
(con soporte para `INT`, `FLOAT`, `VARCHAR` y `BOOLEAN`), ejecución sobre archivos paginados en disco,
un **índice B+Tree persistente** por clave primaria `INT` y un servidor TCP concurrente multihilo
(`db_server`) con cliente REPL (`db_client`).

En la entrega final el servidor deja de ser de solo lectura: soporta la sentencia **`INSERT`**, con
validación semántica, comprobación atómica de clave primaria duplicada, escritura durable
(`fsync`) y actualización del índice bajo un candado por tabla. Un registro insertado por un
cliente es visible de inmediato para cualquier otro y sobrevive a reinicios del servidor.

La suite de **124 pruebas automatizadas** (almacenamiento, B+Tree en memoria y en disco, compilador,
`INSERT`, red, batería de integración contra un oráculo independiente e índice en disco) aprueba
bajo compilación normal, **ThreadSanitizer** y **AddressSanitizer + UBSan**.

---

## 2. Arquitectura Integral Cliente-Servidor Multihilo

El sistema separa lo compartido e inmutable de lo privado por consulta y sesión, y protege con un
candado por tabla lo único que se modifica en tiempo de ejecución:

1. **Capa de red (`src/network/`)**: `TCPServer` crea un socket TCP con `SO_REUSEADDR`, espera
   conexiones con `poll()` junto a un `UniquePipe` de apagado, aplica un límite configurable de
   clientes (`maxClients = 64`), lanza un `std::thread` por sesión protegido con `try/catch` y
   limpia hilos finalizados (`reapFinishedSessions()`).
2. **Frontera red-motor**: `QueryHandler = std::function<db::sql::SQLResponse(const std::string&)>`
   desacopla el protocolo TCP de `SQLEngine::query(sql) const`.
3. **Compilador SQL (`src/lexer/`, `src/parser_ll1/`, `src/semantic_analyzer/`)**:
   - **Lexer**: reconoce palabras reservadas (incluidas `INSERT`, `INTO`, `VALUES`), identificadores,
     números (`INT`, `FLOAT`), cadenas con escapes, literales booleanos y paréntesis.
   - **Parser LL(1)**: gramática de 31 producciones sin conflictos. El símbolo inicial `Stmt` decide
     entre `Query` (`SELECT`) e `InsertStmt` (`INSERT`) con un solo token.
   - **Semántico**: valida tablas/columnas contra `const CatalogManager`, verifica el rango de los
     literales numéricos, restringe `BOOLEAN` a `=` y `<>` y, para `INSERT`, comprueba cantidad de
     valores, tipo de cada literal (con promoción `INT` → `FLOAT`) y que no se usen columnas como valores.
4. **Evaluador y ejecutores (`src/execution_engine/`)**:
   - `ExpressionEvaluator` evalúa el `WHERE` sin estado; compara `INT` con `INT` en `int64_t` exacto
     (preservando precisión por encima de $2^{53}$) y promueve a `double` solo ante un `FLOAT`.
   - `QueryExecutor` elige `Index Scan (B+Tree, disco)` para `<pk_int> = <literal>`,
     `Index Range Scan (B+Tree, disco)` para cotas `<`, `<=`, `>`, `>=` sobre la clave dentro de
     cadenas de `AND`, y `Full Table Scan (disco)` en cualquier otro caso (incluido todo `OR`).
   - `InsertExecutor` ejecuta el `INSERT` bajo el candado exclusivo de la tabla.
   - `TableRegistry` mantiene, por tabla, el `std::shared_mutex`, el índice y el escritor.
5. **Índice (`src/index/`)**: `BPlusTree` (en memoria, usado por la demo de la Fase 1) y
   `DiskBPlusTree` (persistente, usado por el servidor).

```mermaid
flowchart LR
    C["db_client (5+ hilos/terminales)"] -->|"TCP: uint32(htonl) + SQL"| A["TCPServer: accept() + 1 thread/sesion"]
    subgraph S["db_server"]
        A --> H["Hilo privado de sesion: Lexer -> LL(1) -> AST -> Semantico -> Executor"]
        I["Const: CatalogManager, ParseTable"] -.->|"solo lectura"| H
        R["TableRegistry: shared_mutex + indice B+Tree + escritor, por tabla"] <-->|"SELECT: shared_lock / INSERT: unique_lock"| H
    end
    H -->|"ifstream propio / fsync (4096 B)"| D["Disco: data/tables/*.dat + *.idx"]
```

---

## 3. Estrategia de Sincronización del Acceso a Disco

El `DiskManager` original mantiene un único `std::fstream`, por lo que dos hilos llamando `seekg` y
`read` en paralelo sufrirían una condición de carrera sobre el cursor del flujo. Con la
incorporación de `INSERT` el servidor ya no es de solo lectura, así que la estrategia combina
aislamiento por consulta con un candado por tabla:

1. **Lectura de tablas por consulta (`TableScanner`)**: cada `Full Table Scan` instancia su propio
   `storage::TableScanner` con un `std::ifstream` privado de solo lectura y mantiene como máximo
   **una página de 4096 bytes** en memoria a la vez.
2. **Lectura puntual y por rangos**: `readRecord` y `readRecords` abren un flujo local en el hilo de
   la consulta; `readRecords` lee cada página distinta una sola vez.
3. **Candado lectores/escritor por tabla**: `TableRegistry` guarda un `std::shared_mutex` por tabla.
   `SELECT` toma `shared_lock` (muchos lectores simultáneos) e `INSERT` toma `unique_lock` (un solo
   escritor, sin lectores). Ningún hilo toma dos candados de tabla a la vez, por lo que no hay
   interbloqueos.
4. **Comprobación de clave y escritura atómicas**: el `INSERT` verifica la clave primaria y la
   escribe dentro del mismo `unique_lock`. Si no fuera así, dos clientes podrían comprobar a la vez
   "no existe" e insertar ambos (condición de carrera de tipo TOCTOU). Una prueba lanza 8 hilos
   con la misma clave y exige que exactamente uno gane.
5. **Orden de las escrituras y compensación**: primero se escribe la fila en disco (con `fsync`) y
   luego se inserta en el índice; si el índice falla, la fila se deshace con `erase`.
6. **Índice en disco**: `DiskBPlusTree` lee con `pread` y escribe con `pwrite` (sin cursor
   compartido). Un `INSERT` prepara todas las páginas afectadas en memoria y recién entonces las
   escribe. Un `flock` exclusivo impide que dos procesos escriban el mismo `.idx`.
7. **Otros recursos con estado mutable**:
   - `sessionsMutex_` protege el registro de sesiones activas y el conteo contra `maxClients`.
   - `fdMutex` por sesión serializa `::shutdown(fd, SHUT_RDWR)` (en `stop()`) frente a
     `sock.reset()` / `::close(fd)`.
   - `logMutex_` serializa la salida de log y los contadores globales usan `std::atomic`.

---

## 4. Persistencia y Recuperación

**Datos.** Cada tabla es un archivo `.dat` de páginas de 4096 bytes. El escritor del servidor
opera con durabilidad `Fsync`: tras cada página llama a `fsync` y, al crear un archivo, sincroniza
también su directorio. `flush` solo entrega los datos al sistema operativo; `fsync` obliga a
confirmarlos en el dispositivo, lo que protege ante una caída del sistema o un corte de energía
(ante la caída de solo el proceso, el sistema operativo ya conserva los datos).

**Índice.** El B+Tree vive en `<tabla>.idx` (páginas de 4096 bytes: cabecera con checksum y nodos con
checksum FNV-1a). Principio: **el `.dat` es la fuente de verdad y el `.idx` es un atajo que se
puede reconstruir**. Al arrancar, el índice se carga solo si:

1. está marcado como *limpio* (se guardó con un apagado ordenado),
2. la huella del `.dat` guardada (tamaño, fecha de modificación e inodo) coincide con la actual,
3. el grado coincide, y
4. supera `validate()` (checksums, orden de claves, rango de cada subárbol, profundidad uniforme,
   cadena de hojas y conteo de entradas).

En cualquier otro caso se reconstruye recorriendo el `.dat`. Casos:

| Situación | Resultado al reiniciar |
|---|---|
| Apagado ordenado (Ctrl+C / SIGTERM) | `.idx` limpio: se carga sin recorrer la tabla. |
| Caída (`kill -9`, corte de energía) | `.idx` sucio: se reconstruye; el registro insertado sigue en el `.dat`. |
| `.dat` regenerado por fuera (p. ej. `db_seed`) | Huella distinta: se reconstruye. |
| `.dat` cambia con el servidor encendido | Las consultas dejan de usar el índice (recorrido completo, resultado correcto) y el siguiente `INSERT` lo reconstruye. |
| Página del `.idx` dañada | El checksum falla: se reconstruye. |

---

## 5. Descripción del Protocolo TCP

Cada mensaje viaja encapsulado con una cabecera de **4 bytes sin signo en orden de red**
(`htonl`/`ntohl`) seguida del cuerpo UTF-8:

| Mensaje | Dirección | Formato del cuerpo | Límite |
|---|---|---|---|
| Petición | Cliente $\to$ Servidor | Texto SQL terminado en `;` (`SELECT` o `INSERT`) | `64 KiB` (`kMaxRequestBytes`) |
| Éxito (`SELECT`) | Servidor $\to$ Cliente | `OK <filas> <ms>\n<tabla ASCII + resumen>` | `16 MiB` (`kMaxResponseBytes`) |
| Éxito (`INSERT`) | Servidor $\to$ Cliente | `OK 1 <ms>\n1 fila insertada en '<tabla>' (RowID: ...)` | `16 MiB` |
| Error | Servidor $\to$ Cliente | `ERROR <etapa>\n<diagnóstico>` | `16 MiB` |

Decisiones clave de robustez:
- **Framing exacto (`readExact` / `writeAll`)**: bucles ante lecturas/escrituras parciales y reintento ante `EINTR`.
- **Validación temprana de tamaño**: si la longitud recibida supera `64 KiB` (servidor) o `16 MiB`
  (cliente), se rechaza **antes** de reservar memoria (`RecvStatus::TooLarge`) y se cierra la sesión hostil.
- **Resiliencia a desconexiones**: `send(..., MSG_NOSIGNAL)` e ignorar `SIGPIPE` evitan que un
  `Ctrl+C` en un cliente aborte el proceso del servidor.
- **REPL multilínea en `db_client`**: acumula líneas y solo dispara el envío al detectar `;` fuera
  de comillas simples (`'Luis; Perez'` no divide la consulta).

---

## 6. Datos de Prueba, Compilación y Resultados

### Datos generados (`./db_seed`, semilla fija `20261203`)

- `estudiantes` (`data/tables/estudiantes.dat`): **1200 filas**, **27 páginas** de 4096 B (incluye
  enteros $> 2^{53}$, cadenas con `;`, UTF-8, `0.0` y las combinaciones de `BOOLEAN`).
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
| `make test` | 124 pruebas (almacenamiento, B+Tree, índice en disco, compilador, `INSERT`, red, oráculo E5, índice E6) | **124/124 aprobadas** |
| `make tsan` (`-fsanitize=thread -g -O1`) | Las mismas pruebas, incluyendo inserciones y lecturas concurrentes y la carrera de 8 hilos por la misma clave | **124/124 aprobadas, 0 data races** |
| `make asan` (`-fsanitize=address,undefined -g -O1`) | Las mismas pruebas, incluyendo red hostil y 150 conexiones consecutivas | **124/124 aprobadas, 0 fugas / UB** |
| Prueba del `INSERT` entre clientes | Cliente 1 inserta un registro; cliente 2, en otra conexión, lo consulta con `SELECT` | **OK (test automatizado y prueba en vivo)** |
| Clave primaria duplicada | Reinserción de un `id` existente, con y sin índice, y 8 hilos con la misma clave | **Rechazada; exactamente un hilo gana** |
| Reinicio tras apagado ordenado | Índices cargados desde `.idx` sin recorrer las tablas | **OK (`3 cargados de disco`)** |
| Reinicio tras `kill -9` | Índice sucio reconstruido desde el `.dat`; el registro persiste | **OK** |
| Index Scan vs Full Scan (`id = 500`) | Búsqueda por PK `INT` en `estudiantes` (1200 filas) | **Paridad exacta**; I/O reducido de 27 páginas a 3 (2 del árbol + 1 de datos) |
| Index Range Scan | Rangos sobre la PK (`id > 100 AND id < 110`, `id >= 990`) | **Mismas filas y mismo orden que el Full Scan**, con una fracción de las páginas |

---

## 7. Capturas de Ejecución

Registro textual reproducido en el entorno de validación:

```text
$ ./db_seed
estudiantes: 1200 filas, 27 paginas -> data/tables/estudiantes.dat
cursos: 1000 filas, 14 paginas -> data/tables/cursos.dat
matriculas: 1500 filas, 22 paginas -> data/tables/matriculas.dat

$ ./db_server --port 55432
db_server escuchando en 0.0.0.0:55432 | catalogo: data/catalog.csv (10 tablas) | indices B+Tree: 3 (0 cargados de disco) | max_clients: 64
Presione Ctrl+C para apagar ordenadamente.

$ ./db_client -c "INSERT INTO estudiantes VALUES (1201, 20261201, 'Prueba Profe', 20, 'Sistemas', 15.5, TRUE, FALSE);"
OK 1 <ms>
1 fila insertada en 'estudiantes' (RowID: pagina 28, slot 0) -- Plan: Insert (disco) | Tiempo: <ms> ms

$ ./db_client -c "SELECT id, nombre, promedio FROM estudiantes WHERE id = 1201;"
OK 1 <ms>
+------+--------------+----------+
| id   | nombre       | promedio |
+------+--------------+----------+
| 1201 | Prueba Profe | 15.5     |
+------+--------------+----------+
1 fila(s) -- Plan: Index Scan (B+Tree, disco) | I/O: 3 pag | Tiempo: <ms> ms
```

*(Los tiempos y el RowID exacto varían en cada ejecución; reemplazar por la captura real al exportar
el informe.)*

---

## 8. Limitaciones Conocidas

1. **Sentencias soportadas**: solo `SELECT` e `INSERT` sobre una única tabla; sin `UPDATE`, `DELETE`,
   `JOIN` ni agregaciones. El `INSERT` exige todos los valores, en el orden del catálogo, y sin `NULL`.
2. **Sin transacciones ni WAL**: si el proceso muere entre escribir la fila y responder, la fila queda
   guardada y el cliente no lo sabe (un reintento recibiría "clave duplicada"). Además, una escritura
   de página de 4096 bytes no es atómica ante un corte de energía (*torn page*).
3. **Gramática LL(1)**: predicados con la forma `columna operador valor`, sin paréntesis en el `WHERE`.
4. **Índice solo sobre la clave primaria `INT`**, sin índices secundarios. No hay optimizador de
   costos: si el `WHERE` acota la clave, se usa el índice aunque el rango cubra casi toda la tabla.
5. **Sin borrado**: el B+Tree no implementa fusión ni reparto de nodos y las páginas del índice no
   se reutilizan. Tampoco hay caché de páginas propia (se confía en la del sistema operativo).
6. **Granularidad del candado**: un candado por tabla; un `INSERT` bloquea los `SELECT` de esa tabla
   mientras dura. `std::shared_mutex` favorece a los lectores en Linux.
7. **Huella del `.dat`**: tamaño, fecha de modificación e inodo detectan cambios externos, pero no
   equivalen a un hash del contenido.
8. **Operación**: `db_seed` debe ejecutarse con el servidor apagado, y regenera los datos de prueba
   (los registros insertados se pierden).
9. **Plataforma**: `TCPServer`, `db_client` y el índice en disco utilizan APIs POSIX (`poll`,
   `MSG_NOSIGNAL`, `pread`, `flock`), orientados a Linux o WSL.
