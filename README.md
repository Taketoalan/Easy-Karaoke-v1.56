# Easy Karaoke v1.56

![icon](/img/easy-karaoke.png)

Aplicación de escritorio en C con interfaz GTK3 para buscar y descargar 
letras de canciones, incluyendo letras sincronizadas (formato LRC) para karaoke.

## Características

- Búsqueda por **artista** y **canción** usando la API pública de [LRCLIB](https://lrclib.net).
- Lista de resultados con información de pista, artista, álbum, duración y disponibilidad de sincronización.
- Visualización de la letra:
  - Sincronizada (LRC) con marcas de tiempo.
  - Texto plano cuando no hay versión sincronizada.
- Vista previa tipo karaoke: resalta la línea actual según el tiempo (reproducir/pausar/detener).
- Guardado de letras como:
  - `.lrc` (sincronizada)
  - `.txt` (texto plano)
- Compatible con Ultrabar2026 (Copiar el contenido de archivo .lrc en 
  la pestaña letras y guardar) y luego dar click en el boton Karaoke y 
  se mostrara la letra de la cancion en modo karaoke.

## Ventana Principal

![img](/img/img1.png)

## Buscando letra de canción

![img](/img/img2.png)

## Compatibilidad con Ultrabar2026 (Pestaña Letras (ingresando contenido de archivo.lrc y después dando click en Guardar))

![img](/img/img4.png)

## Después de dar click en karaoke se muestra el karaoke de la canción

![img](/img/img5.png)

## Acerca de

![img](/img/img3.png)

## Dependencias

- `gtk+-3.0`
- `libcurl`
- `json-glib-1.0`
- `gcc` y `make`

En sistemas basados en Debian/Ubuntu:

```bash
sudo apt install build-essential libgtk-3-dev libcurl4-openssl-dev libjson-glib-dev
```

## Compilación

```bash
make
```

## Ejecución

```bash
./Easy-Karaoke-v1.56
```

## Uso

1. Escribe el nombre del artista y/o la canción.
2. Pulsa **Buscar** (o presiona Enter).
3. Selecciona un resultado de la lista.
4. Si la letra tiene tiempos, usa **Vista previa** para ver el resaltado tipo karaoke.
5. Guarda la letra con **Guardar .lrc** o **Guardar .txt**.

## Notas

- Requiere conexión a internet para consultar la API de LRCLIB.
- No todas las canciones tienen letra sincronizada disponible; en esos casos se mostrará la letra en texto plano (si existe).

