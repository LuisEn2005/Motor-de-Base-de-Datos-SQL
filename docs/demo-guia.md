# Guía de demostración

Comandos para mostrar, en orden, todo lo que pide el enunciado y la prueba del `INSERT` entre dos
clientes. Los resultados de las consultas de lectura se validaron contra los datos sembrados por
`db_seed`. Los tiempos varían según la máquina.

> Nota: los conteos de filas dependen de la semilla fija de `db_seed`. Si se cambia la semilla o el
> generador, hay que volver a calcularlos.

## 0. Preparación (una vez)

```bash
pkill -INT db_server; sleep 1    # si hubiera un servidor viejo, apagarlo ordenadamente
make clean
make server client seed          # compila desde cero
./db_seed                        # estudiantes: 1200 filas, cursos: 1000, matriculas: 1500
make test                        # 124/124
make tsan                        # sin data races   (guardar la salida para el informe)
make asan                        # sin errores de memoria
```

**Rutina de demo segura** (repetirla antes de empezar cada ensayo o exposición):

```bash
pkill -INT db_server; sleep 1    # 1. servidor APAGADO
./db_seed                        # 2. datos limpios (borra lo insertado en ensayos anteriores)
rm -f data/tables/*.idx          # 3. opcional: fuerza reconstruir los índices
./db_server                      # 4. debe decir "(0 cargados de disco)"
```

Nunca ejecutar `./db_seed` con el servidor encendido.

## 1. Levantar el servidor (terminal S)

```bash
./db_server
```

Muestra el puerto, las tablas del catálogo, cuántos índices B+Tree hay (3) y cuántos se cargaron
desde disco. Solo están pobladas `estudiantes`, `cursos` y `matriculas`. **Dejar esta terminal
visible**: cada conexión, desconexión y cierre de sesión se registra ahí.

Otras opciones: `./db_server --port 6000 --max-clients 10`.

## 2. LA PRUEBA DEL PROFESOR: INSERT en un cliente, SELECT en otro

Cada invocación con `-c` abre una **conexión distinta**, así que son dos clientes.

**Cliente 1 (terminal A): inserta un registro**

```bash
./db_client -c "INSERT INTO estudiantes VALUES (1201, 20261201, 'Prueba Profe', 20, 'Sistemas', 15.5, TRUE, FALSE);"
```

Esperado: `OK 1 ...` y `1 fila insertada en 'estudiantes' (RowID: pagina .., slot ..)`.

**Cliente 2 (terminal B): consulta y ve el registro**

```bash
./db_client -c "SELECT * FROM estudiantes WHERE id = 1201;"
```

Esperado: 1 fila con `Prueba Profe`, `Plan: Index Scan (B+Tree, disco)` y `I/O: 3 pag`.

Variante con dos clientes interactivos abiertos a la vez (terminales A y B con `./db_client`):
insertar en A y, sin cerrar B, ejecutar el `SELECT` en B.

**Comprobaciones adicionales (en el mismo cliente o en otro):**

```sql
SELECT * FROM estudiantes;                 -- ahora 1201 filas
INSERT INTO estudiantes VALUES (1201, 1, 'Duplicado', 20, 'Sistemas', 10.0, TRUE, TRUE);
```

La segunda debe responder `ERROR Ejecucion` con `Clave primaria duplicada: id = 1201`, y la
cantidad de filas no cambia. Errores de validación del `INSERT` (la conexión sigue abierta):

```sql
INSERT INTO estudiantes VALUES (1202, 1);                       -- ERROR Semantico: cantidad de valores
INSERT INTO estudiantes VALUES ('x', 1, 'a', 1, 'b', 1.0, TRUE, TRUE);   -- ERROR Semantico: tipo
INSERT INTO estudiantes VALUES (id, 1, 'a', 1, 'b', 1.0, TRUE, TRUE);    -- ERROR Semantico: solo literales
INSERT INTO estudiantes VALUES ();                              -- ERROR Sintactico
```

## 3. Persistencia: el registro sobrevive a un reinicio

**Apagado ordenado** (Ctrl+C en la terminal S) y arranque de nuevo:

```bash
./db_server            # debe decir "(3 cargados de disco)": los índices no se reconstruyen
./db_client -c "SELECT * FROM estudiantes WHERE id = 1201;"     # sigue ahí
```

**Caída brusca** (el índice queda "sucio" y se reconstruye):

```bash
./db_server -q &
./db_client -c "INSERT INTO estudiantes VALUES (1202, 20261202, 'Tras Caida', 21, 'Sistemas', 14.0, TRUE, FALSE);"
pkill -9 db_server
./db_server            # "(2 cargados de disco)": el índice de estudiantes se reconstruyó
./db_client -c "SELECT * FROM estudiantes WHERE id = 1202;"     # el registro sigue ahí
```

Qué explicar: el archivo `.dat` es la fuente de verdad y se escribe con `fsync`; el `.idx` es un
atajo que se valida al arrancar. Con `kill -9` el sistema operativo conserva el dato aunque no
hubiera `fsync`; la garantía de `fsync` es ante una caída del sistema o un corte de energía, que no
se puede mostrar en vivo.

## 4. Un cliente interactivo (terminal A)

```bash
./db_client                      # o: ./db_client 127.0.0.1 55432
```

Las consultas terminan en `;` y pueden escribirse en varias líneas. `exit` para salir.

### 4.1 Proyección completa y parcial

```sql
SELECT * FROM estudiantes;
SELECT * FROM cursos;
SELECT nombre, promedio FROM estudiantes WHERE promedio >= 19.5;
SELECT id, nota FROM matriculas WHERE id >= 1 AND id <= 5;
```

Esperado (con los datos recién sembrados): 1200 filas / 1000 filas / 48 filas / 5 filas. Cada
respuesta incluye el total de filas, el plan, las páginas leídas y el tiempo. La última usa
`Index Range Scan (B+Tree, disco)`.

### 4.2 Filtros simples y compuestos (operadores y tipos distintos)

```sql
SELECT id, nombre FROM estudiantes WHERE nombre = 'Ana Torres' AND id <= 800;
SELECT nombre FROM estudiantes WHERE nombre = 'Luis; Perez';
SELECT id, nombre, carrera FROM estudiantes WHERE activo = TRUE AND edad >= 18 AND promedio > 15.0;
SELECT nombre FROM estudiantes WHERE edad < 17 OR becado = TRUE;
SELECT id, nota FROM matriculas WHERE aprobado = TRUE AND nota >= 18.0;
SELECT titulo FROM cursos WHERE costo > 1000 AND vigente = TRUE;
SELECT nombre FROM estudiantes WHERE nombre <> 'x' AND id >= 1190;
```

Esperado (datos recién sembrados): 11 / 0 / 195 / 630 / 156 / 302 / 11 filas. La segunda consulta
muestra que un `;` dentro de comillas no termina la sentencia.

### 4.3 Consultas sin coincidencias

```sql
SELECT id FROM estudiantes WHERE edad > 200;
SELECT * FROM estudiantes WHERE id = 99999;
```

Esperado: `(0 filas)` en ambas, sin error y **la conexión sigue abierta**.

### 4.4 Plan de ejecución: Index Scan, Index Range Scan y Full Table Scan

```sql
SELECT * FROM estudiantes WHERE id = 777;
SELECT * FROM estudiantes WHERE id = 777 AND activo = TRUE;
SELECT * FROM cursos WHERE codigo = 150;
SELECT * FROM estudiantes WHERE id > 100 AND id < 110;
SELECT * FROM estudiantes WHERE id >= 1190;
SELECT nombre FROM estudiantes WHERE id = 777 OR id = 778;
SELECT * FROM estudiantes WHERE edad = 20;
```

- Las tres primeras usan `Index Scan (B+Tree, disco)` y leen **3 páginas** (2 del árbol y 1 de
  datos) en lugar de las 27 / 14 del recorrido completo.
- La cuarta y la quinta usan `Index Range Scan (B+Tree, disco)`: un descenso al árbol y recorrido
  por las hojas enlazadas. La cuarta devuelve 9 filas con muy pocas páginas leídas.
- La sexta (`OR`) y la séptima (columna sin índice) usan `Full Table Scan (disco)` con 27 páginas.

### 4.5 Errores léxicos, sintácticos y semánticos (la conexión no se corta)

```sql
SELECT @ FROM estudiantes;
SELECT FROM estudiantes;
SELECT zzz FROM estudiantes;
SELECT * FROM nada;
SELECT id FROM estudiantes WHERE edad = 'abc';
SELECT id FROM estudiantes WHERE activo > TRUE;
SELECT id FROM estudiantes WHERE id = 99999999999999999999;
SELECT * FROM usuarios;
```

Esperado, en orden: `ERROR Lexico`, `ERROR Sintactico`, `ERROR Semantico` (columna inexistente),
`ERROR Semantico` (tabla inexistente), `ERROR Semantico` (tipos incompatibles), `ERROR Semantico`
(BOOLEAN solo admite `=` y `<>`), `ERROR Semantico` (entero fuera de rango) y, la última,
`ERROR Ejecucion` (la tabla está en el catálogo pero no tiene archivo). Esa última solo falla
mientras nadie haya hecho un `INSERT` en `usuarios`: el primer `INSERT` crea el archivo.

## 5. Consultas de una sola línea (sin REPL)

```bash
./db_client -c "SELECT nombre, promedio FROM estudiantes WHERE promedio >= 19.5 AND activo = TRUE;"
```

## 6. Concurrencia: 3 a 5 clientes sobre la misma tabla

### Opción A: 5 terminales (la más vistosa)

Abrir 5 terminales, ejecutar `./db_client` en cada una y lanzar a la vez, **una distinta por
terminal**:

```sql
SELECT id, nombre FROM estudiantes WHERE id = 100;      -- terminal 1
SELECT id, nombre FROM estudiantes WHERE id = 200;      -- terminal 2
SELECT id, nombre FROM estudiantes WHERE id = 300;      -- terminal 3
SELECT id, nombre FROM estudiantes WHERE id = 400;      -- terminal 4
SELECT id, nombre FROM estudiantes WHERE id = 500;      -- terminal 5
```

Cada cliente debe recibir **exactamente la fila de su propio id**, sin mezcla. Repetir con
consultas pesadas (`SELECT * FROM estudiantes;`) en todas a la vez.

### Opción B: lecturas e inserciones a la vez

```bash
for i in 1 2 3 4 5; do
  ./db_client -c "INSERT INTO cursos VALUES ($((2000+i)), 'Demo $i', 3, 100.0, TRUE, FALSE);" &
done
wait
./db_client -c "SELECT codigo, titulo FROM cursos WHERE codigo >= 2000;"
```

Esperado: 5 inserciones exitosas y 5 filas en el `SELECT`. Si se repite el mismo bloque, las 5
fallan por clave duplicada. Para mostrar que dos clientes no pueden ganar la misma clave:

```bash
for i in 1 2 3 4 5; do
  ./db_client -c "INSERT INTO cursos VALUES (3000, 'Carrera $i', 3, 100.0, TRUE, FALSE);" &
done
wait
./db_client -c "SELECT * FROM cursos WHERE codigo = 3000;"      # exactamente 1 fila
```

### Opción C: carga sostenida (5 clientes × 200 consultas)

```bash
for i in 1 2 3 4 5; do
  ( for n in $(seq 1 200); do
      ./db_client -c "SELECT * FROM estudiantes WHERE promedio > 10.$((n % 10));" > /dev/null
    done; echo "cliente $i terminó" ) &
done
wait
```

En la terminal S se ve la ráfaga de sesiones abriéndose y cerrándose. Al terminar, `ss` no debe
mostrar conexiones colgadas:

```bash
ss -tn state established '( sport = :55432 )'
```

## 7. Desconexión abrupta con otros clientes activos

1. Terminal A: `./db_client` y ejecutar `SELECT * FROM matriculas;`.
2. Terminal B: `./db_client`, dejar una consulta a medio escribir (sin `;`), por ejemplo
   `SELECT * FROM estu`.
3. En la terminal B pulsar **Ctrl+C** (cierre forzado).
4. Terminal S: aparece que la sesión de B terminó; el servidor sigue vivo.
5. Terminal A: ejecutar otra consulta; responde con normalidad.

Variante con un cliente que muere en pleno resultado grande:

```bash
(echo "SELECT * FROM matriculas;"; sleep 30) | ./db_client
# pulsar Ctrl+C durante el sleep
```

## 8. Límite de clientes (opcional)

```bash
./db_server --max-clients 2            # en la terminal S
# abrir 3 ./db_client: el tercero recibe "ERROR Red ... limite de conexiones alcanzado"
```

## 9. Apagado ordenado

En la terminal S, **Ctrl+C**. Muestra "Apagando db_server ordenadamente…", guarda los índices y, al
terminar, el total de conexiones atendidas y consultas ejecutadas. Los clientes que seguían
conectados reciben el cierre de la conexión.

## 10. Problemas frecuentes

| Síntoma | Causa y solución |
|---|---|
| `Error en bind(): Address already in use` | Hay otro `db_server` vivo. `ss -ltnp \| grep 55432`, luego `pkill -INT db_server`. O usar otro puerto con `--port`. |
| Un `SELECT` por clave devuelve 0 filas pero `SELECT *` sí muestra la fila | Índice desactualizado (el `.dat` se regeneró con el servidor encendido). Apagar el servidor, `rm -f data/tables/*.idx` y arrancar de nuevo. |
| Faltan los registros insertados en ensayos | Se ejecutó `./db_seed`, que regenera los datos. Es lo esperado. |
| `(0 cargados de disco)` en cada arranque | Normal tras `db_seed` o `kill -9`. Tras un apagado ordenado debe decir `(3 cargados de disco)`. |
