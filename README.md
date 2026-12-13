# Cardputer Command Runner

İlk prototip Cardputer Zero'nun Linux konsolunda çalışır.

```sh
mkdir -p build
g++ -std=c++17 -Wall -Wextra -Wpedantic src/main.cpp -o build/cardputer-command-runner
./build/cardputer-command-runner
```

Ok tuşlarıyla veya K (yukarı) ve J (aşağı) tuşlarıyla bir komut seç.
Enter ile çalıştır. Çıktıda aynı tuşlarla kaydır. Esc komut listesine döner,
Q listeden çıkar.

Komutlar oturum kullanıcısının yetkileriyle çalışır. `ethercat master` çıktısı,
kullanıcının `/dev/EtherCAT0` erişimi yoksa izin hatasını gösterir.

Çıktı komut bitince görünür. Komut çalışırken Esc iptal eder. Komut beş
saniyede bitmezse zaman aşımı mesajıyla listeye dönülür.
