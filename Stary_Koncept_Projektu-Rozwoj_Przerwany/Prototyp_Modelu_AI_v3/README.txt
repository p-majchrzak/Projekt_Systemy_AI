DZIUPLA VISION - PAKIET Z MODULem CAM
======================================

ARCHITEKTURA
------------
CAM -> IMG -> SVR -> AI -> SVR -> MAIL

MODULY I ADRESY
---------------
SVR  : Seeed XIAO ESP32-C3, AP 192.168.4.1
IMG  : Seeed XIAO ESP32-C3, 192.168.4.10
AI   : Seeed XIAO ESP32-S3, 192.168.4.11
MAIL : Seeed XIAO ESP32-S3, 192.168.4.12
CAM  : Waveshare ESP32-S3-CAM OV5640, 192.168.4.13

WGRYWANIE
---------
SVR:
  SVR/serwer/serwer.ino
  Wymagany obok: DziuplaVisionPages.h

IMG:
  IMG/img/img.ino
  Wymagany obok: ImgPage.h

AI:
  AI/AI/AI.ino
  Wymagana biblioteka Edge Impulse z ListRecognition_inferencing.h

MAIL:
  MAIL/MAIL/MAIL.ino
  Przed wgraniem uzupelnij HOTSPOT_PASSWORD, BREVO_API_KEY i SENDER_EMAIL.

CAM:
  CAM/CAM/CAM.ino
  Plytka Waveshare ESP32-S3-CAM-OV5640 (SKU 33699).

PRZEPŁYW
--------
1. Uzytkownik otwiera IMG pod http://192.168.4.10.
2. Wpisuje e-mail i klika WYKONAJ ZDJECIE I WYSLIJ.
3. IMG pobiera pojedynczy JPEG z CAM /capture.
4. Przegladarka skaluje i kadruje obraz do 240x240 RGB888 (172800 B).
5. IMG wysyla obraz multipart do SVR /api/image.
6. SVR strumieniuje RGB do AI /api/classify.
7. AI klasyfikuje obraz i raportuje wynik do SVR /api/result.
8. SVR przekazuje zadanie do MAIL /api/task.
9. MAIL wysyla wiadomosc tekstowa tylko dla label=list, is_letter=true i confidence >= 0.65.
   E-mail nie zawiera zalacznika ze zdjeciem.

UWAGI
-----
- CAM robi pojedyncze zdjecie na zadanie; nie uruchamia streamingu.
- Konwersja JPEG -> RGB888 odbywa sie w przegladarce na urzadzeniu uzytkownika,
  a nie w pamieci XIAO ESP32-C3.
- MAIL w obecnym projekcie przelacza sie na hotspot telefonu o SSID IPPM,
  aby uzyskac dostep do Internetu. Ustaw jego haslo i dane Brevo.
- Domyslne logowanie panelu SVR to admin/admin - zmien je przed uzyciem poza testami.
- Kod nie zostal skompilowany na Twoim komputerze ani przetestowany na fizycznych
  plytkach. Najpierw wgraj i sprawdz CAM, nastepnie IMG, SVR, AI i MAIL.
