# Cardputer Command Runner

İlk prototip Cardputer Zero'nun Linux konsolunda çalışır.
Derlemek için nlohmann/json başlıkları gerekir (Debian paketi `nlohmann-json3-dev`).

```sh
mkdir -p build
g++ -std=c++17 -Wall -Wextra -Wpedantic src/main.cpp -o build/cardputer-command-runner
./build/cardputer-command-runner
```

Ok tuşlarıyla veya F (yukarı) ve X (aşağı) tuşlarıyla bir komut seç.
Enter ile çalıştır. Çıktıda aynı tuşlarla kaydır. Esc komut listesine döner,
Q listeden çıkar.

**A** ile komut ekle, **E** ile seçili komutu düzenle. Backspace son karakteri,
Ctrl+U tüm satırı siler. Enter kaydeder, Esc formu kapatır. Komut ancak
listeden seçip Enter'a bastığında çalışır. Liste varsayılan olarak
`~/.config/cardputer-command-runner/commands.json` dosyasına kaydedilir.
`XDG_CONFIG_HOME` ayarlıysa o dizin kullanılır.

**C** ile seçili komutu ve zaman aşımını kopyala. Kopya listenin sonuna
kaydedilir ve düzenlemek için seçili hale gelir.

**D** ile seçili komut için silme onayını aç. Enter siler ve listeyi kaydeder,
Esc listeye döner. Listede en az bir komut kalır.

**T** ile seçili komutun zaman aşımını milisaniye olarak ayarla. Örneğin
`10000` 10 saniyedir. Enter kaydeder, Esc değişikliği iptal eder.

Özel komutlar `/bin/sh -c` ile çalışır. Borular, tırnaklama ve yönlendirmeler
kabuk kurallarına tabidir. Etkileşimli komutlara klavyeden girdi iletilmez.

Komutlar oturum kullanıcısının yetkileriyle çalışır. `ethercat master` çıktısı,
kullanıcının `/dev/EtherCAT0` erişimi yoksa izin hatasını gösterir.

Çıktı komut bitince görünür. Komut çalışırken Esc iptal eder. Varsayılan
zaman aşımı beş saniyedir. Bu süre dolduğunda mesajla birlikte listeye dönülür.

Çıktı ekranında **S** ile sonucu kaydet. Log dosyaları varsayılan olarak
`~/.local/share/cardputer-command-runner/logs/` dizinine yazılır.
`XDG_DATA_HOME` ayarlıysa o dizin kullanılır. Log komutu, kayıt zamanını,
çıkış kodunu, süreyi ve birleştirilmiş stdout/stderr çıktısını içerir.

Ana menüde **L** ile kayıtlı logları aç. En yeni dosyalar üstte görünür.
**F/X** ile bir dosya seç, Enter ile aç ve Esc ile geri dön.
Arşivde **D** silme onayını açar. Enter seçili logu siler, Esc vazgeçer.
