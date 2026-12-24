# Быстрый старт

Коротко и по шагам: от чистой Ubuntu до образа для своего телефона, который загружается одной командой. Подробности
каждого шага в английских документах, ссылки рядом. Полный путь до Darwin 27 на телефоне описан в
[darwin27-ubuntu.ru.md](../boot/darwin27-ubuntu.ru.md).

## 1. Машина

```sh
tools/setup-ubuntu.sh --check     # чего не хватает (группы: check, kernel, loader, qemu, phone)
tools/setup-ubuntu.sh             # поставить всё
make check                          # всё, что проверяется без телефона: должно пройти
```

Заголовки `iPhoneOS16.5.sdk` и, по желанию, theos ставятся отдельно: [building.md](building.md).

## 2. Свой телефон в своём репозитории

Ядро не привязано ни к одному телефону: всё, что относится к устройству (адреса, пины, питание, какие части
включать), лежит в пакете устройства, `board.dts` и `soc.dtsi`. Пакет можно держать в отдельном репозитории:

```sh
adb shell su -c 'cat /sys/firmware/fdt' > fdt.dtb     # дерево устройства с телефона под Android, нужен root
dtc -I dtb -O dts fdt.dtb > phone.dts
tools/device.py init ../mido --name mido --soc sm7325 --dts phone.dts --description "Мой телефон"
```

Получится репозиторий с пакетом, `BUILDING.md`, `.gitignore` (IPSW, прошивки и дерево устройства Android туда не
попадут) и проверкой на каждый push. Из `phone.dts` пакет получает адреса блоков, ядра, панель и кнопки; чего в
дереве нет, заполните по [porting.md](../porting/porting.md): каждый ключ объяснён в
`pexpert/boards/_template/board.dts`. Чтобы проверять пакет, подтяните его в рабочую копию ядра:
`tools/device.py add --from ../mido`. Чего ему не хватает до первой загрузки, скажет `tools/boards.py doctor mido`,
что телефон может включить дальше, `tools/boards.py status mido`; после правки в `../mido`
`tools/device.py update mido` берёт её снова. Потом закоммитьте и запушьте репозиторий туда, откуда его смогут
склонировать другие.

## 3. Ядро и образ одной командой

```sh
make phone FROM=https://github.com/вы/mido.git
```

Это подтянет пакет (`tools/device.py add --from`), соберёт ядро и загрузчик и сделает **один образ** в
`build/images/mido/`:

| Файл | Что это |
| --- | --- |
| `mido.payload` | Загрузчик, ядро и аргументы загрузки в одном контейнере |
| `boot.img` | То же вместе с UEFI телефона (если сборка UEFI лежит в `firmware/mido/uefi/`, а в `board.dts` есть раздел `uefi { }`: [porting.md](../porting/porting.md), шаг 2) |
| `manifest.json` | Что вошло в образ: коммит, пакет, аргументы, SHA-256 каждого файла |
| `README.md` | Как его загрузить |

Другой набор аргументов: `make image DEVICE=mido DEFCONFIG=phone_look` (`tools/defconfig.py --list` перечисляет все).

## 4. Загрузка

С загрузчика телефона (`adb reboot bootloader`):

```sh
fastboot boot build/images/mido/boot.img
```

Ничего не записывается в память телефона: всё работает из RAM, перезагрузка возвращает Android. В QEMU тот же образ
загружается так же, как на телефоне: `tools/qemu-kernel.sh --image build/images/qemu-virt/qemu-virt.payload`
([images.md](images.md)).

Для прогонов с журналом и сводкой по частям есть `tools/bench`: он запускает наш загрузчик по USB и тоже ничего не
пишет в память телефона.

```sh
BENCH_BOARD=mido make ready     # всё ли на месте: ядро и загрузчик знают телефон и не старше исходников, «личность», малый образ
BENCH_BOARD=mido make day       # прогоны по порядку; журналы и summary.md в logs/day-ВРЕМЯ/
```

План дня и что должен сказать каждый прогон: [phone-test.ru.md](../boot/phone-test.ru.md).

## 5. Какой это iPhone для Darwin

Darwin определяет, на каком устройстве работает, по свойствам из дерева устройства iPhone: модель, экран,
вибромотор. Это данные Apple: в репозитории и в опубликованных образах их нет. Добавьте свои, из своего IPSW:

```sh
tools/image.py personalize build/images/mido/boot.img --identity DeviceTree.bin   # получится boot-mine.img
```

Вместо `DeviceTree.bin` можно передать сам IPSW: `--identity iPhone.ipsw --model n104ap` (n104ap — это iPhone12,1).
`DeviceTree.bin` оставляет рядом с IPSW `userland/darwin/tools/unpack.sh`. Загрузчик возьмёт эти свойства из образа и напишет
в журнал `identity: from the payload (...)`.

## 6. Образ в репозиторий телефона

```sh
make publish DEVICE=mido REPO=../mido
cd ../mido && git add images && git commit -m "images: первый образ" && git push
```

Образ ляжет в `images/ВЕРСИЯ/`, а `images/README.md` перечислит все версии. Публикация откажет, если в образе есть
данные Apple, образ системы или файл не совпадает с манифестом. `boot.img` с UEFI телефона (там драйверы
производителя) кладётся только с `--with-uefi`, если вам можно его публиковать.

## 7. Работа над кодом

| Нужно | Команда |
| --- | --- |
| Какие тесты запускать после правки файла | `tools/tests-for.py --changed` (по [MAINTAINERS](../MAINTAINERS)) |
| Один тест драйвера отдельно | `tests/mutate.sh ИМЯ_test board/файл.c x x` (`tools/tests-for.py` подскажет точную команду) |
| Заготовка нового драйвера | `tools/new-driver.py ИМЯ --in КАТАЛОГ` (драйвер, его тест, строка в `make check` и MAINTAINERS) |
| Проверить, что тест ловит поломку | `tests/mutate.sh ИМЯ_test board/файл.c 'было' 'стало'` |
| Всё перед коммитом | `make check` |
| Исходники релиза | `tools/release.sh 1.0` (архив, SHA256SUMS и заметки из CHANGELOG в `build/release/`) |

Куда какое изменение относится, расписано в [CONTRIBUTING.md](../../.github/CONTRIBUTING.md). План проверки на телефоне по
шагам: [phone-test.ru.md](../boot/phone-test.ru.md).
