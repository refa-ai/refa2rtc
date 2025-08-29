
# Camrec Single

Прототип системы записи/рестрима RTSP → FLV сегментами.

## Сборка

Положите рядом файлы `sqlite3.c` и `sqlite3.h` (амальгамация SQLite).

```bash
mkdir build
cd build
cmake ..
make -j4
```

Зависимости:
- FFmpeg (libavformat, libavcodec, libavutil)
- pthread
- sqlite3 (вшит в проект через sqlite3.c)

## Запуск

Положите `config.json` и `cameras.json` рядом с бинарником.
Запустите:

```bash
./camrec_single
```
