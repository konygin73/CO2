#include <Arduino.h>
#include <SensirionI2cScd4x.h>
#include <Wire.h>
#include <WiFi.h>
#include <esp_bt.h>
#include "driver/rtc_io.h" // Библиотека для управления пинами в режиме сна

// ================= НАСТРОЙКА РЕЖИМА ОТЛАДКИ =================
#define DEBUG 0
// ============================================================

#if DEBUG
  #define DEBUG_BEGIN(speed) Serial.begin(speed); delay(500)
  #define DEBUG_PRINT(x)     Serial.print(x)
  #define DEBUG_PRINTLN(x)   Serial.println(x)
  #define DEBUG_PRINTF(...)  Serial.printf(__VA_ARGS__)
  #define DEBUG_FLUSH()      Serial.flush()
#else
  #define DEBUG_BEGIN(speed)
  #define DEBUG_PRINT(x)
  #define DEBUG_PRINTLN(x)
  #define DEBUG_PRINTF(...)
  #define DEBUG_FLUSH()
#endif

#define uS_TO_S_FACTOR 1000000ULL  

#define LED_ATTENTION 12  // Светодиод 1: Внимание (Желтый)
#define LED_GOOD      13  // Светодиод 2: Норма (Зеленый)
#define LED_BAD       15  // Светодиод 3: Плохо (Красный)

SensirionI2cScd4x scd4x;

// Переменная в RTC-памяти. Она выживает после Deep Sleep.
RTC_DATA_ATTR int current_sleep_time = 300; 

void goToSleep();

void setup0() {
    Serial.begin(115200);
    delay(1000);
    Serial.println("\n=== ЗАПУСК ПРИНУДИТЕЛЬНОЙ КАЛИБРОВКИ ===");

    Wire.begin(21, 22);
    scd4x.begin(Wire, 0x62);

    // 1. Обязательно останавливаем измерения перед калибровкой
    scd4x.stopPeriodicMeasurement();
    delay(500);

    // 2. Прогреваем датчик. Чтобы откалибровать, ему нужно поработать хотя бы 3-5 секунд
    Serial.println("Включение датчика для прогрева на свежем воздухе...");
    scd4x.startPeriodicMeasurement();
    
    // Ждем 12 секунд на улице
    for (int i = 0; i < 12; i++) {
        delay(1000);
        Serial.print(".");
    }
    Serial.println();

    // Снова останавливаем, чтобы применить калибровку
    scd4x.stopPeriodicMeasurement();
    delay(500);

    // 3. Выполняем калибровку на значение 415 ppm (среднее значение для улицы)
    Serial.println("Отправка команды калибровки на 415 ppm...");
    uint16_t frcCorrection = 0;
    // Функция принимает целевое значение (415) и возвращает величину коррекции в frcCorrection
    uint16_t error = scd4x.performForcedRecalibration(415, frcCorrection);

    if (error) {
        Serial.print("Ошибка калибровки! Код ошибки: ");
        Serial.println(error);
    } else {
        Serial.println("УСПЕШНО! Датчик откалиброван.");
        Serial.print("Величина внесенного смещения: ");
        // Если вернулось 0xffff (65535), значит датчик не смог откалиброваться
        Serial.println((int16_t)frcCorrection); 
    }

    Serial.println("Калибровка завершена. Теперь можете вернуть прошлый основной скетч.");
    Serial.println("========================================");
}

void setup() {
    int16_t err;
    bool isDataReady = false;
    uint16_t co2 = 0;
    float temperature = 0;
    float humidity = 0;

    // ПРИНУДИТЕЛЬНОЕ ВЫКЛЮЧЕНИЕ РАДИОМОДУЛЕЙ ДЛЯ СБЕРЕЖЕНИЯ БАТАРЕИ
    WiFi.mode(WIFI_OFF);
    btStop();

    DEBUG_BEGIN(115200);
    
    DEBUG_PRINTLN("\n========================================");
    DEBUG_PRINTF("ESP32 проснулась! Предыдущий интервал сна был: %d сек.\n", current_sleep_time);

    // 1. Сбрасываем фиксацию со ВСЕХ пинов после предыдущего сна
    gpio_hold_dis((gpio_num_t)LED_ATTENTION);
    gpio_hold_dis((gpio_num_t)LED_GOOD);
    gpio_hold_dis((gpio_num_t)LED_BAD);

    pinMode(LED_ATTENTION, OUTPUT);
    pinMode(LED_GOOD, OUTPUT);
    pinMode(LED_BAD, OUTPUT);

    // Гасим все светодиоды перед новым замером
    digitalWrite(LED_ATTENTION, LOW);
    digitalWrite(LED_GOOD, LOW);
    digitalWrite(LED_BAD, LOW);

    // Перед стартом Wire переводим пины шины в режим обычного выхода и принудительно "отпускаем" в HIGH
    pinMode(21, OUTPUT);
    pinMode(22, OUTPUT);
    digitalWrite(21, HIGH);
    digitalWrite(22, HIGH);
    delay(10);

    Wire.begin(21, 22);
    // Задаем таймаут шины 50мс. Если шина зависнет, функции не заблокируют ESP32 намертво
    Wire.setTimeOut(50);
    
    delay(200);  // Даём шине I2C стабилизироваться после сна
    scd4x.begin(Wire, 0x62);

    delay(100);
    // Останавливаем старые измерения (если они были)
    scd4x.stopPeriodicMeasurement();
    delay(200);  // Увеличенная задержка
    //scd4x.reinit();
    //delay(200);
    
    // Будим датчик (на случай если он уснул)
    scd4x.wakeUp();
    delay(1000);  // Ждём пока проснётся
    
    // Сбрасываем настройки
    err = scd4x.reinit();
    DEBUG_PRINTF("reinit вернул: %d\n", err);
    delay(500);

    DEBUG_PRINTLN("Включение датчика и прогрев...");
    err = scd4x.startPeriodicMeasurement();
    if (err != 0) {
        DEBUG_PRINTF("КРИТИЧЕСКАЯ ОШИБКА: startPeriodicMeasurement вернул код %d\n", err);
        goToSleep(); 
    }

    DEBUG_PRINTLN("Запуск цикла прогрева (считываем и пропускаем первые 2 замера)...");

    // Делаем ровно 3 цикла опроса (каждый цикл займет около 5 секунд ожидания датчика)
    for (int checkCount = 1; checkCount <= 3; checkCount++) {
        isDataReady = false;
        int secondsPassed = 0;

        // Ждем готовности очередного замера (не более 7 секунд)
        while (!isDataReady && secondsPassed < 7) {
            delay(1000);
            secondsPassed++;
            scd4x.getDataReadyStatus(isDataReady);
        }

        if (isDataReady) {
            // Считываем данные, тем самым автоматически очищая буфер датчика
            scd4x.readMeasurement(co2, temperature, humidity);
            DEBUG_PRINTF("Замер №%d выполнен на %d-й сек. Текущий CO2: %d ppm\n", checkCount, secondsPassed, co2);
        } else {
            DEBUG_PRINTF("Ошибка: Замер №%d ушел в таймаут!\n", checkCount);
        }
    }

    if (isDataReady && co2 > 0) {
        DEBUG_PRINTLN("--------- РЕЗУЛЬТАТЫ ЗАМЕРА ---------");
        DEBUG_PRINTF("CO2: %d ppm | T: %.2f C | H: %.2f %%\n", co2, temperature, humidity);
        DEBUG_PRINTLN("-------------------------------------");
            
        // ФИЛЬТР: Если CO2 < 300 ppm — это ошибка/не прогрев, игнорируем
        if (co2 < 200) {
            DEBUG_PRINTLN("ВНИМАНИЕ: Аномально низкий CO2. Датчик не прогрелся. Пропускаем замер.");
            digitalWrite(LED_GOOD, HIGH);
            digitalWrite(LED_ATTENTION, HIGH);
            current_sleep_time = 60;
        }
        else if (co2 <= 850) {
            DEBUG_PRINTLN("Статус: ХОРОШО. Сон на 5 минут.");
            digitalWrite(LED_GOOD, HIGH);
            current_sleep_time = 300;
        } 
        else if (co2 > 850 && co2 <= 1300) {
            DEBUG_PRINTLN("Статус: ВНИМАНИЕ! Сон уменьшен до 1 минуты.");
            digitalWrite(LED_ATTENTION, HIGH);
            current_sleep_time = 60;
        } 
        else {
            DEBUG_PRINTLN("Статус: ОПАСНО! Сон уменьшен до 1 минуты.");
            digitalWrite(LED_BAD, HIGH);
            current_sleep_time = 60;
        }
    } else {
        DEBUG_PRINTLN("Таймаут: Данные не готовы.");
        digitalWrite(LED_GOOD, HIGH);
        digitalWrite(LED_ATTENTION, HIGH);
        digitalWrite(LED_BAD, HIGH);
        current_sleep_time = 60;
    }

    // Выключаем измерительный контур датчика для экономии энергии
    scd4x.stopPeriodicMeasurement();
    delay(500); // Даем датчику время уйти в Idle mode
    Wire.end(); // Выключаем I2C контроллер ESP32
    
    // Включаем фиксацию состояния пинов, чтобы выбранный светодиод горел во время сна
    gpio_hold_en((gpio_num_t)LED_ATTENTION);
    gpio_hold_en((gpio_num_t)LED_GOOD);
    gpio_hold_en((gpio_num_t)LED_BAD);
    
    goToSleep();
}

void loop() {
    // Пустой, так как используется Deep Sleep
}

void goToSleep() {
    DEBUG_PRINTF("Вход в режим Deep Sleep на %d секунд...\n", current_sleep_time);
    DEBUG_PRINTLN("========================================\n");
    DEBUG_FLUSH();
    
    esp_sleep_enable_timer_wakeup(current_sleep_time * uS_TO_S_FACTOR);
    esp_deep_sleep_start();
}
