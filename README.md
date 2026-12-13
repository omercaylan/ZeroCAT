# Cardputer Command Runner

İlk prototip Cardputer Zero'nun Linux konsolunda çalışır.
Derlemek için nlohmann/json başlıkları gerekir (Debian paketi `nlohmann-json3-dev`).

```sh
mkdir -p build
g++ -std=c++17 -Wall -Wextra -Wpedantic src/main.cpp -o build/cardputer-command-runner
./build/cardputer-command-runner
```

Ok tuşlarıyla veya K (yukarı) ve J (aşağı) tuşlarıyla bir komut seç.
Enter ile çalıştır. Çıktıda aynı tuşlarla kaydır. Esc komut listesine döner,
Q listeden çıkar.

**A** ile komut ekle. Enter kaydeder, Esc formu kapatır. Yeni komut ancak
listeden seçip Enter'a bastığında çalışır. Liste varsayılan olarak
`~/.config/cardputer-command-runner/commands.json` dosyasına kaydedilir.
`XDG_CONFIG_HOME` ayarlıysa o dizin kullanılır.

Özel komutlar `/bin/sh -c` ile çalışır. Borular, tırnaklama ve yönlendirmeler
kabuk kurallarına tabidir. Etkileşimli komutlara klavyeden girdi iletilmez.

Komutlar oturum kullanıcısının yetkileriyle çalışır. `ethercat master` çıktısı,
kullanıcının `/dev/EtherCAT0` erişimi yoksa izin hatasını gösterir.

Çıktı komut bitince görünür. Komut çalışırken Esc iptal eder. Varsayılan
zaman aşımı beş saniyedir. Bu süre dolduğunda mesajla birlikte listeye dönülür.
