# Guía de demostración

Comandos para mostrar, en orden, todo lo que pide el enunciado (sección 6). Todas las consultas de
esta guía se validaron contra los datos sembrados por `db_seed`; los resultados esperados son los
que se indican. Los tiempos varían según la máquina.

> Nota: los conteos de filas dependen de la semilla fija de `db_seed`. Si se cambia la semilla o el
> generador, hay que volver a calcularlos.

## 0. Preparación (una vez)

```bash
make clean
make server client seed          # compila desde cero (el profesor lo hará así)
./db_seed                        # estudiantes: 1200 filas, cursos: 1000, matriculas: 1500
make test                        # 94/94
make tsan                        # 94/94 sin data races   (guardar la salida para el informe)
make asan                        # 94/94 sin errores de memoria
```

## 1. Levantar el servidor (terminal S)

```bash
./db_server
```

Muestra el puerto, las tablas del catálogo y cuántos índices B-Tree construyó (3). Mostrará una línea de
aviso con las tablas del catálogo sin archivo (`usuarios`, `productos`, …): es esperado, solo están
pobladas `estudiantes`, `cursos` y `matriculas`. **Dejar esta terminal visible**: cada conexión,
desconexión y cierre de sesión se registra ahí.

Otras opciones: `./db_server --port 6000 --max-clients 10`.

## 2. Un cliente interactivo (terminal A)

```bash
./db_client                      # o: ./db_client 127.0.0.1 55432
```

Las consultas terminan en `;` y pueden escribirse en varias líneas. `exit` para salir.

### 2.1 Proyección completa y parcial

```sql
SELECT * FROM estudiantes;
SELECT * FROM cursos;
SELECT nombre, promedio FROM estudiantes WHERE promedio >= 19.5;
SELECT id, nota FROM matriculas WHERE id >= 1 AND id <= 5;
```

Esperado: 1200 filas / 1000 filas / 48 filas / 5 filas. Cada respuesta incluye el total de filas,
el plan, las páginas leídas y el tiempo.

### 2.2 Filtros simples y compuestos (operadores y tipos distintos)

```sql
SELECT nombre FROM estudiantes WHERE nombre = 'Ana Maria Quispe';
SELECT nombre FROM estudiantes WHERE nombre = 'Luis; Perez';
SELECT id, nombre, carrera FROM estudiantes WHERE activo = TRUE AND edad >= 18 AND promedio > 15.0;
SELECT nombre FROM estudiantes WHERE edad < 17 OR becado = TRUE;
SELECT id, nota FROM matriculas WHERE aprobado = TRUE AND nota >= 18.0;
SELECT titulo FROM cursos WHERE costo > 1000 AND vigente = TRUE;
SELECT nombre FROM estudiantes WHERE nombre <> 'x' AND id >= 1190;
```

Esperado: 1 / 1 / 197 / 631 / 156 / 303 / 11 filas. La segunda consulta muestra que un `;` dentro de
comillas no termina la sentencia. Los nombres con acentos (`María José Ñañez`) salen alineados.

### 2.3 Consultas sin coincidencias

```sql
SELECT id FROM estudiantes WHERE edad > 200;
SELECT * FROM estudiantes WHERE id = 99999;
```

Esperado: `(0 filas)` en ambas, sin error y **la conexión sigue abierta** (probar otra consulta a
continuación).

### 2.4 Plan de ejecución: Index Scan vs Full Table Scan

```sql
SELECT * FROM estudiantes WHERE id = 777;
SELECT * FROM estudiantes WHERE id = 777 AND activo = TRUE;
SELECT * FROM cursos WHERE codigo = 150;
SELECT * FROM matriculas WHERE id = 10;
SELECT nombre FROM estudiantes WHERE id = 777 OR id = 778;
SELECT nombre FROM estudiantes WHERE nombre = 'Ana Maria Quispe';
```

- Las cuatro primeras usan `Index Scan (B-Tree, disco)` y leen **3 páginas** (la clave primaria
  indexada) en lugar de las 29 / 15 / 22 del recorrido completo.
- La quinta (`OR`) y la sexta (columna no indexada) usan `Full Table Scan (disco)` con 29 páginas.

### 2.5 Errores léxicos, sintácticos y semánticos (la conexión no se corta)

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
`ERROR Ejecucion` (la tabla está en el catálogo pero no tiene archivo). Después de cada error
se puede seguir consultando en la misma sesión.

## 3. Consultas de una sola línea (sin REPL)

```bash
./db_client -c "SELECT nombre, promedio FROM estudiantes WHERE promedio >= 19.5 AND activo = TRUE;"
```

## 4. Concurrencia: 3 a 5 clientes sobre la misma tabla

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

### Opción B: un solo comando

```bash
for i in 1 2 3 4 5; do
  ./db_client -c "SELECT id, nombre FROM estudiantes WHERE id = $((i*100));" > /tmp/cliente$i.txt &
done
wait
head -n 6 /tmp/cliente*.txt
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

## 5. Desconexión abrupta con otros clientes activos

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

## 6. Límite de clientes (opcional)

```bash
./db_server --max-clients 2            # en la terminal S
# abrir 3 ./db_client: el tercero recibe "ERROR Red ... limite de conexiones alcanzado"
```

## 7. Apagado ordenado

En la terminal S, **Ctrl+C**. Muestra "Apagando db_server ordenadamente…" y, al terminar, el total de
conexiones atendidas y consultas ejecutadas. Los clientes que seguían conectados reciben el cierre de
la conexión.

## Lista de comprobación antes de exponer

- [ ] `make clean && make server client seed` compila sin warnings.
- [ ] `./db_seed` ejecutado (sin esto, las tablas no existen y toda consulta da `ERROR Ejecucion`).
- [ ] `make test`, `make tsan` y `make asan` guardados (capturas para el informe).
- [ ] Capturas de la demo: proyecciones, filtros, 0 filas, plan Index vs Full, 3 tipos de error,
      5 clientes simultáneos, desconexión con Ctrl+C y apagado del servidor.
- [ ] Puerto 55432 libre (`ss -ltn | grep 55432`).
