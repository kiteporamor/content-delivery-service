# Content Delivery Service

Краткий HTTP-сервер на C для отдачи статических файлов.

## Запуск

1. Сборка и запуск:

```bash
gcc -O2 -Wall -Wextra main.c -o content-delivery-service
./content-delivery-service
```

## Использование

- Открыть в браузере: http://127.0.0.1:8080/

```bash
curl -I http://127.0.0.1:8080/a.txt
```

- Поддерживаются методы GET и HEAD

## Логирование

События пишутся в `server.log` в формате:

```text
YYYY-MM-DD HH:MM:SS IP METHOD PATH STATUS SIZE
```
