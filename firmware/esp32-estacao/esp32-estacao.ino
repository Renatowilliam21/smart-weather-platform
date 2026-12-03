/***************************************************************************
 * SMART WEATHER PLATFORM
 * Firmware v2.13 (ESP32 WROOM-32 tradicional, GPIO21/22 + Wire1 GPIO25/33)
 *
 * Sensores suportados (deteccao automatica por chip ID + redundancia):
 *   - Globo negro (ITGU): AHT10 isolado no Wire1 (SDA=25, SCL=33 a 50 kHz)
 *     com fallback automatico no boot para DHT22 (GPIO 4) nas placas antigas
 *   - Ambiente (temperatura/umidade): SHT41 > BME280 > AHT10 (Wire) > Globo negro (fallback)
 *   - Pressao/altitude: BME280 ou BMP280 (identificado pelo chip ID)
 *   - Qualidade do ar: ENS160 (CO2 equivalente, TVOC, AQI) - o AHT21 do
 *     modulo combo e detectado pelo mesmo codigo do AHT10 no Wire principal
 *     (endereco 0x38 - o AHT10 do globo negro roda isolado no Wire1 para
 *     nao conflitar nem travar o BMP280/demais sensores do barramento padrao)
 *   - GUVA-S12SD (UV) e LDR / VEML7700 (luminosidade)
 *   - Pluviometro de bascula PB10 (0.25 mm/pulso) com filtro digital anti-ruido
 *   - Anemometro (GPIO 27) e suporte opcional a Biruta (GPIO 32)
 * Modulos OPCIONAIS (detectados automaticamente no boot):
 *   - RTC DS3231 / DS1307 (0x68): se ausente, usa o horario do servidor ao receber
 *   - EEPROM AT24C32 (0x50): se ausente, usa fila de 1 posicao na RAM (sem
 *     persistencia contra queda de energia, mas com nova tentativa ate
 *     conseguir enviar). Assim que a EEPROM for instalada fisicamente,
 *     o firmware passa a usar a fila completa (~88 registros) sozinho,
 *     sem precisar de nenhuma alteracao de codigo.
 *
 * Historico resumido de versoes (detalhes completos no README.md):
 *   v2.2: EEPROM/RTC opcionais, com deteccao automatica e fallback em RAM
 *   v2.3: formula do ITU corrigida para Buffington et al. (1982)
 *   v2.4: corrige conflito de inicializacao do Watchdog Timer
 *   v2.5: adiciona sensor SHT41 (alta precisao) como prioridade maxima
 *   v2.6: adiciona sensor ENS160 (qualidade do ar: CO2eq/TVOC/AQI)
 *   v2.7: nao descarta o ciclo inteiro se so o sensor UV falhar
 *   v2.8: adiciona Teste de Degrau (OMM) e Indice de Calor NOAA
 *   v2.9: corrige validacao do indice "proximoRegistro" da EEPROM
 *   v2.10: adiciona pluviometro de bascula (chuva_mm), anemometro
 *          (vel_vento) e sensor VEML7700 (luminosidade em lux)
 *   v2.11: adiciona suporte ao AHT10 no globo negro via segundo barramento
 *          I2C por hardware (Wire1: SDA=25, SCL=33 a 50 kHz), mantendo
 *          fallback automatico para o DHT22 (GPIO 4) nas estacoes antigas
 *   v2.12: unifica ciclo de 30s, calibra pluviometro PB10 em 0.25 mm/pulso,
 *          adiciona filtro digital anti-ruido em tempo real via FreeRTOS,
 *          separa confirmacao de envio entre Local e Producao e mantem
 *          biruta (GPIO 32) desativada por padrao (BIRUTA_INSTALADA = false)
 *          para nao enviar leituras flutuantes sem sensor fisico
 *   v2.13: corrige escrita na EEPROM AT24C32 (endereco de 2 bytes no
 *          cabecalho da fila + ACK polling no lugar do delay(5) fixo, que
 *          corrompia registros e travava os envios), autoteste da EEPROM no
 *          boot com fallback automatico para RAM, validacao completa da data
 *          do RTC antes de enviar registrado_em, sincronizacao do RTC via
 *          NTP (UTC-3) e flag ANEMOMETRO_INSTALADO
 ***************************************************************************/

//==============================
// BIBLIOTECAS
//==============================
#include <WiFi.h>
#include <WiFiManager.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <DHT.h>
#include <Wire.h>
#include <Adafruit_Sensor.h>
#include <Adafruit_BME280.h>
#include <Adafruit_BMP280.h>
#include <Adafruit_AHTX0.h>
#include <Adafruit_SHT4x.h>
#if __has_include(<Adafruit_VEML7700.h>)
#include <Adafruit_VEML7700.h>
#define SUPORTE_VEML7700 1
#else
#define SUPORTE_VEML7700 0
#endif
#include "ScioSense_ENS160.h"
#include <RTClib.h>
#include <Preferences.h>
#include <esp_task_wdt.h>
#include <time.h>
#include <math.h>

//==============================
// PINOS ESP32 WROOM-32 (tradicional - GPIO21 disponivel)
//==============================
#define DHT_PIN 4
#define DHT_TYPE DHT22
#define LDR_PIN 34
#define UV_PIN 35
#define SDA_PIN 21
#define SCL_PIN 22
// Segundo barramento I2C por hardware (Wire1) dedicado ao AHT10 do globo negro.
// SCL usa GPIO 33 (vizinho do GPIO 25 na placa) para manter o GPIO 26 livre
// para a interrupcao do pluviometro, e roda a 50 kHz para tolerar cabos longos.
#define GLOBO_SDA_PIN 25
#define GLOBO_SCL_PIN 33
#define GLOBO_I2C_CLOCK_HZ 50000UL
#define BOTAO_RESET_PIN 0
#define ENDERECO_EEPROM_I2C 0x50
#define ENDERECO_RTC_I2C 0x68
#define PLUVIOMETRO_PIN 26
#define ANEMOMETRO_PIN 27
#define DIRECAO_VENTO_PIN 32

// Sensores mecanicos opcionais por estacao:
// - ANEMOMETRO_INSTALADO: deixe "true" nas duas estacoes que possuem
//   anemometro fisico no GPIO 27; mude para "false" nas demais para nao ler
//   ruido em pino aberto nem enviar vel_vento falso.
// - BIRUTA_INSTALADA: mantenha "false" enquanto nenhuma estacao tiver biruta
//   no GPIO 32 (evita angulos aleatorios de pino analogico flutuando).
const bool ANEMOMETRO_INSTALADO = true;
const bool BIRUTA_INSTALADA = false;

//==============================
// WATCHDOG
//==============================
const int WDT_TIMEOUT_SEGUNDOS = 90;

//==============================
// FAIXAS FISICAS PLAUSIVEIS
//==============================
const float TEMP_MIN_VALIDA = -10.0;
const float TEMP_MAX_VALIDA = 65.0;
const float UMIDADE_MIN_VALIDA = 5.0;
const float UMIDADE_MAX_VALIDA = 100.0;
const float UV_MAX_VALIDO = 15.0;
const float PRESSAO_MIN_VALIDA = 800.0;
const float PRESSAO_MAX_VALIDA = 1100.0;

//==============================
// OBJETOS DE SENSOR
//==============================
DHT dht(DHT_PIN, DHT_TYPE);
Adafruit_BME280 bme;
Adafruit_BMP280 bmp;
Adafruit_AHTX0 aht;      // AHT10/AHT21 de ambiente no barramento padrao Wire (21/22)
Adafruit_AHTX0 ahtGlobo; // AHT10 do globo negro isolado no Wire1 (25/33)
Adafruit_SHT4x sht4 = Adafruit_SHT4x();
#if SUPORTE_VEML7700
Adafruit_VEML7700 veml = Adafruit_VEML7700();
#endif
ScioSense_ENS160 ens160_addr52(ENS160_I2CADDR_0); // 0x52
ScioSense_ENS160 ens160_addr53(ENS160_I2CADDR_1); // 0x53
ScioSense_ENS160 *ens160 = nullptr;
RTC_DS3231 rtc;
Preferences preferencias;
WebServer servidorAdmin(80);

//==============================
// DISPONIBILIDADE DOS SENSORES/MODULOS (detectada no boot)
//==============================
bool ahtGloboDisponivel = false;
bool bmeDisponivel = false;
bool bmpDisponivel = false;
bool ahtDisponivel = false;
bool sht4Disponivel = false;
bool vemlDisponivel = false;
bool ens160Disponivel = false;
bool rtcDisponivel = false;
bool eepromDisponivel = false;

bool bmeSaudavel = false;
bool ahtSaudavel = false;
bool sht4Saudavel = false;

String fonteAmbienteAtual = "nenhuma";

//==============================
// CONFIGURACAO SERVIDORES (LOCAL + PRODUCAO)
//==============================
String servidorUrlLocal, tokenLocal;
String servidorUrlProducao, tokenProducao;

String ultimoStatusLocal = "aguardando";
String ultimoStatusProducao = "aguardando";

//==============================
// INTERVALOS (envio a cada 30 segundos)
//==============================
const unsigned long INTERVALO_COLETA_MS = 15000;          // coleta 1 amostra a cada 15s (2 amostras por ciclo de 30s)
const unsigned long INTERVALO_AGREGACAO_MS = 30000;       // fecha a media e envia a cada 30s
const unsigned long INTERVALO_TENTATIVA_ENVIO_MS = 15000; // nova tentativa rapida caso o envio falhe

unsigned long ultimaColeta = 0;
unsigned long ultimaAgregacao = 0;
unsigned long ultimaTentativaEnvio = 0;

//==============================
// ACUMULADORES
//==============================
struct Acumulador {
    double soma = 0;
    int quantidade = 0;

    void adicionar(float valor) {
        if (!isnan(valor)) {
            soma += valor;
            quantidade++;
        }
    }

    float media() const {
        return quantidade > 0 ? (float)(soma / quantidade) : NAN;
    }

    void limpar() {
        soma = 0;
        quantidade = 0;
    }
};

struct AcumuladorAngular {
    double somaSin = 0;
    double somaCos = 0;
    int quantidade = 0;

    void adicionar(float anguloGraus) {
        if (!isnan(anguloGraus)) {
            float rad = anguloGraus * PI / 180.0;
            somaSin += sin(rad);
            somaCos += cos(rad);
            quantidade++;
        }
    }

    float media() const {
        if (quantidade == 0) return NAN;
        float mediaSin = somaSin / quantidade;
        float mediaCos = somaCos / quantidade;
        float angulo = atan2(mediaSin, mediaCos) * 180.0 / PI;
        if (angulo < 0) angulo += 360.0;
        return angulo;
    }

    void limpar() {
        somaSin = 0;
        somaCos = 0;
        quantidade = 0;
    }
};

Acumulador acTempGloboNegro, acUmidGloboNegro;
Acumulador acTempAr, acUmidAr;
Acumulador acPressao, acAltitude;
Acumulador acCo2, acTvoc, acAqi;
Acumulador acUV, acLDR;
AcumuladorAngular acDirecaoVento;

//==============================
// CONTADORES DE DIAGNOSTICO
//==============================
unsigned long leiturasDescartadasFaixa = 0;
unsigned long registrosDescartadosChecksum = 0;
unsigned long trocasDeFonteAmbiente = 0;

// Teste de Degrau (WMO): rejeita saltos bruscos e fisicamente implausiveis
// entre leituras consecutivas (variacao maxima de 3.0C por amostra),
// complementando a validacao de faixa absoluta ja existente.
const float DEGRAU_MAX_VARIACAO_C = 3.0;
float ultimaTempGloboNegroValida = NAN;
float ultimaTempArValida = NAN;
unsigned long degrauRejeicoes = 0;

bool passaTesteDegrau(float novoValor, float &ultimoValorValido) {
    if (isnan(ultimoValorValido)) {
        ultimoValorValido = novoValor;
        return true;
    }
    if (fabs(novoValor - ultimoValorValido) > DEGRAU_MAX_VARIACAO_C) {
        degrauRejeicoes++;
        return false;
    }
    ultimoValorValido = novoValor;
    return true;
}

//==============================
// REGISTRO (usado tanto na fila EEPROM quanto no fallback em RAM)
//==============================
struct RegistroMeteorologico {
    uint16_t ano;
    uint8_t mes, dia, hora, minuto, segundo;
    float tempGloboNegro, umidGloboNegro;
    float tempAr, umidAr;
    float pressao, altitude;
    float indiceUV, luminosidade;
    float co2, tvoc, aqi;
    float ITGU, ITU;
    float indiceCalor;
    float chuvaMm, velVento, direcaoVento;
    uint8_t enviado; // Bitmask (1 byte, compativel com bool legado): 0=pendente, 0x01=legado ok, 0x02=local ok, 0x04=producao ok
    uint32_t checksum;
};

const uint8_t ENVIO_PENDENTE = 0x00;
const uint8_t ENVIO_LEGADO_OK = 0x01;
const uint8_t ENVIO_LOCAL_OK = 0x02;
const uint8_t ENVIO_PRODUCAO_OK = 0x04;
const uint8_t ENVIO_COMPLETO = ENVIO_LOCAL_OK | ENVIO_PRODUCAO_OK;

const int TAM_REGISTRO = sizeof(RegistroMeteorologico);
const int ENDERECO_CONTROLE = 0;
const int ENDERECO_DADOS = 32;
const int CAPACIDADE_EEPROM_BYTES = 4096;
const int MAX_REGISTROS = (CAPACIDADE_EEPROM_BYTES - ENDERECO_DADOS) / TAM_REGISTRO;

// Pluviometro de bascula PB10: cada basculamento equivale a 0.25 mm de chuva.
// Filtro digital anti-ruido (EMI / rede eletrica / repique mecanico):
//   1) A interrupcao FALLING apenas acorda imediatamente (em microssegundos)
//      a tarefa dedicada "tarefaPluviometro" via notificacao FreeRTOS segura em IRAM.
//   2) A tarefa faz 7 leituras do pino espacadas de 1 ms (janela de 6 ms) e exige
//      pelo menos 5 leituras em LOW (descarta 100% dos picos eletricos/EMI de
//      microssegundos, tolerando eventual repique inicial da lamina do reed switch).
//   3) Exige que o contato volte a abrir (2 leituras HIGH seguidas) em ate 2s,
//      evitando contagem falsa caso o cabo entre em curto com GND.
//   4) Aplica janela morta (debounce) de 450 ms apos cada pulso valido e limpa
//      notificacoes residuais de repique na abertura.
const float MM_POR_PULSO_CHUVA = 0.25;
const float CHUVA_MAX_MM_POR_CICLO = 50.0;
const int AMOSTRAS_VALIDACAO_CHUVA = 7;
const int MIN_AMOSTRAS_BAIXAS_CHUVA = 5;
const unsigned long TIMEOUT_ABERTURA_REED_MS = 2000;
const unsigned long DEBOUNCE_CHUVA_MS = 450;

volatile unsigned long pulsosChuvaContador = 0;
volatile unsigned long pulsosChuvaRuidoDescartados = 0;
TaskHandle_t taskPluviometroHandle = NULL;

// Anemometro: formula padrao (km/h = pulsos/segundo x 2.4) usada em
// anemometros de copo hobby comuns.
const float CONSTANTE_ANEMOMETRO = 2.4;
volatile unsigned long pulsosVentoContador = 0;
volatile unsigned long ultimoPulsoVentoMs = 0;

void IRAM_ATTR isrPluviometro() {
    if (taskPluviometroHandle != NULL) {
        BaseType_t despertarTarefa = pdFALSE;
        vTaskNotifyGiveFromISR(taskPluviometroHandle, &despertarTarefa);
        if (despertarTarefa == pdTRUE) {
            portYIELD_FROM_ISR();
        }
    }
}

void tarefaPluviometro(void *pvParameters) {
    for (;;) {
        // Dorme sem consumir CPU ate ocorrer uma borda de descida (FALLING) no GPIO 26
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        // Etapa 1: Valida largura minima do pulso (7 amostras em 0..6 ms)
        int leiturasBaixas = 0;
        for (int i = 0; i < AMOSTRAS_VALIDACAO_CHUVA; i++) {
            if (digitalRead(PLUVIOMETRO_PIN) == LOW) {
                leiturasBaixas++;
            }
            if (i + 1 < AMOSTRAS_VALIDACAO_CHUVA) {
                vTaskDelay(pdMS_TO_TICKS(1));
            }
        }

        if (leiturasBaixas < MIN_AMOSTRAS_BAIXAS_CHUVA) {
            pulsosChuvaRuidoDescartados++;
            // Pausa curta para amortecer rajadas de EMI (ex.: partida de compressor)
            // e limpa notificacoes espurias geradas nesse intervalo.
            vTaskDelay(pdMS_TO_TICKS(5));
            ulTaskNotifyTake(pdTRUE, 0);
            continue;
        }

        // Etapa 2: Confirma que o reed switch reabriu dentro do tempo fisico maximo
        unsigned long inicioEsperaMs = millis();
        int leiturasAltasSeguidas = 0;
        bool contatoReabriu = false;

        while ((millis() - inicioEsperaMs) < TIMEOUT_ABERTURA_REED_MS) {
            if (digitalRead(PLUVIOMETRO_PIN) == HIGH) {
                leiturasAltasSeguidas++;
                if (leiturasAltasSeguidas >= 2) {
                    contatoReabriu = true;
                    break;
                }
            } else {
                leiturasAltasSeguidas = 0;
            }
            vTaskDelay(pdMS_TO_TICKS(2));
        }

        if (contatoReabriu) {
            noInterrupts();
            pulsosChuvaContador++;
            interrupts();

            // Etapa 3: Debounce de 450 ms contra repique mecanico da bascula
            vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_CHUVA_MS));
        } else {
            // Cabo em curto com GND ou reed switch colado (> 2s): aguarda liberar
            pulsosChuvaRuidoDescartados++;
            while (digitalRead(PLUVIOMETRO_PIN) == LOW) {
                vTaskDelay(pdMS_TO_TICKS(50));
            }
            vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_CHUVA_MS));
        }

        // Descarta qualquer notificacao residual acumulada durante o pulso/debounce
        ulTaskNotifyTake(pdTRUE, 0);
    }
}

void IRAM_ATTR isrAnemometro() {
    unsigned long agora = millis();
    if (agora - ultimoPulsoVentoMs > 10) {
        pulsosVentoContador++;
        ultimoPulsoVentoMs = agora;
    }
}

int totalRegistros = 0;
int proximoRegistro = 0;

RegistroMeteorologico registroPendenteRAM;
bool registroPendenteRAMValido = false;

//==============================
// PROTOTIPOS
//==============================
void inicializarSensores();
byte identificarChipBmx(byte endereco);
bool detectarEeprom();
bool aguardarEepromPronta(unsigned long timeoutMs = 20);
bool dataHoraValida(const DateTime &dt);
bool rtcParadoOuSemHora();
void sincronizarRtcViaNTP();
void coletarAmostra();
void lerGloboNegro(float &temperatura, float &umidade);
void lerAmbiente(float &temperatura, float &umidade, float globoTempJaLido, float globoUmidJaLido);
void lerPressaoAltitude(float &pressao, float &altitude);
void lerQualidadeAr(float &co2, float &tvoc, float &aqi);
float lerUV();
float lerLDR();
float lerDirecaoVento();
void tarefaPluviometro(void *pvParameters);
bool faixaValida(float valor, float minimo, float maximo);
bool escreverEEPROM(int endereco, byte valor);
byte lerEEPROM(int endereco);
void salvarControleEEPROM();
void carregarControleEEPROM();
uint32_t calcularChecksum(const RegistroMeteorologico &r);
void gravarRegistroPendente();
bool lerRegistro(int indice, RegistroMeteorologico &registro);
void gravarRegistro(int indice, RegistroMeteorologico registro);
void tentarDrenarFila();
String montarJSON(const RegistroMeteorologico &r);
bool enviarParaUmServidor(const char *url, const char *token, const String &json, String &status);
float calcularPontoOrvalho(float temperatura, float umidade);
float calcularITGU(float temperatura, float umidade);
float calcularITU(float temperatura, float umidade);
float calcularIndiceCalor(float temperatura, float umidade);
String classificarIndiceCalor(float indiceCalor);
String classificar(float indice);
void carregarConfiguracao();
void configurarWiFi();
void configurarServidorAdmin();

//====================================================
// SETUP
//====================================================
void setup() {
    Serial.begin(115200);
    delay(1000);

    pinMode(BOTAO_RESET_PIN, INPUT_PULLUP);

    pinMode(PLUVIOMETRO_PIN, INPUT_PULLUP);
    delay(10); // estabiliza o pull-up no cabo antes de habilitar a interrupcao
    xTaskCreatePinnedToCore(tarefaPluviometro, "Pluviometro", 2048, NULL, 3,
                            &taskPluviometroHandle, 1);
    attachInterrupt(digitalPinToInterrupt(PLUVIOMETRO_PIN), isrPluviometro, FALLING);

    if (ANEMOMETRO_INSTALADO) {
        pinMode(ANEMOMETRO_PIN, INPUT_PULLUP);
        attachInterrupt(digitalPinToInterrupt(ANEMOMETRO_PIN), isrAnemometro, FALLING);
    } else {
        pinMode(ANEMOMETRO_PIN, INPUT_PULLDOWN);
    }

    Serial.println("\n==============================");
    Serial.println(" SMART WEATHER PLATFORM v2.13 ");
    Serial.println(" ESP32 (Wire 21/22 + Wire1 25/33) ");
    Serial.println("==============================");

    // O core Arduino-ESP32 ja inicializa um watchdog padrao (com timeout
    // curto) antes do nosso setup() rodar. Se nao desativarmos esse
    // watchdog padrao primeiro, nossa configuracao de tempo maior e
    // ignorada silenciosamente (erro "TWDT already initialized"), e o
    // watchdog padrao acaba reiniciando o ESP32 no meio de operacoes
    // legitimas - como aguardar o servidor de producao "acordar" de
    // hibernacao, o que pode levar ate 50s.
    esp_task_wdt_deinit();

    esp_task_wdt_config_t configuracaoWdt = {
        .timeout_ms = (uint32_t)(WDT_TIMEOUT_SEGUNDOS * 1000),
        .idle_core_mask = (1 << portNUM_PROCESSORS) - 1,
        .trigger_panic = true,
    };
    esp_task_wdt_init(&configuracaoWdt);
    esp_task_wdt_add(NULL);
    Serial.printf("Watchdog ativo (timeout %ds).\n", WDT_TIMEOUT_SEGUNDOS);

    inicializarSensores();

    if (eepromDisponivel) {
        carregarControleEEPROM();
        Serial.printf("Fila persistente ativa (EEPROM). Capacidade: %d registros.\n", MAX_REGISTROS);
    } else {
        Serial.println("AVISO: EEPROM nao detectada. Usando buffer de 1 registro na RAM (sem protecao contra queda de energia).");
    }

    carregarConfiguracao();
    configurarWiFi();
    sincronizarRtcViaNTP();
    configurarServidorAdmin();

    Serial.println("Sistema pronto!");
}

//====================================================
// LOOP PRINCIPAL
//====================================================
void loop() {
    esp_task_wdt_reset();

    servidorAdmin.handleClient();

    if (Serial.available()) {
        String comando = Serial.readStringUntil('\n');
        comando.trim();
        if (comando == "resetar_wifi") {
            WiFiManager wm;
            wm.resetSettings();
            delay(1000);
            ESP.restart();
        }
        if (comando == "status_fila") {
            if (eepromDisponivel) {
                Serial.printf("Fila (EEPROM): %d/%d | Fonte ambiente: %s | Trocas: %lu | Descartes faixa: %lu | Descartes checksum: %lu | Ruido chuva filtrado: %lu\n",
                    totalRegistros, MAX_REGISTROS, fonteAmbienteAtual.c_str(), trocasDeFonteAmbiente,
                    leiturasDescartadasFaixa, registrosDescartadosChecksum, pulsosChuvaRuidoDescartados);
            } else {
                Serial.printf("Fila (RAM, sem EEPROM): %s | Fonte ambiente: %s | Trocas: %lu | Descartes faixa: %lu | Ruido chuva filtrado: %lu\n",
                    registroPendenteRAMValido ? "1 pendente" : "vazia", fonteAmbienteAtual.c_str(),
                    trocasDeFonteAmbiente, leiturasDescartadasFaixa, pulsosChuvaRuidoDescartados);
            }
        }
        if (comando == "sensores") {
            Serial.printf("Globo Negro: %s | SHT41: %s | BME280: %s | BMP280: %s | AHT10(Amb): %s | ENS160: %s | VEML7700: %s | Biruta: %s | RTC: %s | EEPROM: %s\n",
                ahtGloboDisponivel ? "AHT10 (Wire1 25/33)" : "DHT22 (GPIO4)",
                sht4Disponivel ? "sim" : "nao",
                bmeDisponivel ? "sim" : "nao",
                bmpDisponivel ? "sim" : "nao",
                ahtDisponivel ? "sim" : "nao",
                ens160Disponivel ? "sim" : "nao",
                vemlDisponivel ? "sim" : "nao",
                BIRUTA_INSTALADA ? "ativa (GPIO32)" : "desativada",
                rtcDisponivel ? "sim" : "nao",
                eepromDisponivel ? "sim" : "nao");
        }
    }

    if (WiFi.status() != WL_CONNECTED) {
        WiFi.reconnect();
        delay(5000);
        return;
    }

    unsigned long agora = millis();

    if (agora - ultimaColeta >= INTERVALO_COLETA_MS || ultimaColeta == 0) {
        coletarAmostra();
        ultimaColeta = agora;
    }

    if (agora - ultimaAgregacao >= INTERVALO_AGREGACAO_MS || ultimaAgregacao == 0) {
        gravarRegistroPendente();
        ultimaAgregacao = agora;
        ultimaTentativaEnvio = 0; // dispara o envio imediatamente ao fechar o ciclo
    }

    if (agora - ultimaTentativaEnvio >= INTERVALO_TENTATIVA_ENVIO_MS || ultimaTentativaEnvio == 0) {
        tentarDrenarFila();
        ultimaTentativaEnvio = agora;
    }
}

//====================================================
// SENSORES - INICIALIZACAO (deteccao automatica)
//====================================================

byte identificarChipBmx(byte endereco) {
    Wire.beginTransmission(endereco);
    Wire.write(0xD0);
    if (Wire.endTransmission(false) != 0) return 0;

    Wire.requestFrom(endereco, (byte)1);
    if (!Wire.available()) return 0;

    return Wire.read();
}

bool aguardarEepromPronta(unsigned long timeoutMs) {
    unsigned long inicio = millis();
    while ((millis() - inicio) < timeoutMs) {
        Wire.beginTransmission(ENDERECO_EEPROM_I2C);
        if (Wire.endTransmission() == 0) {
            return true;
        }
        delay(1);
    }
    return false;
}

bool detectarEeprom() {
    Wire.beginTransmission(ENDERECO_EEPROM_I2C);
    if (Wire.endTransmission() != 0) return false;

    // Autoteste real de escrita/leitura no byte reservado 31 (antes de ENDERECO_DADOS=32).
    // Se a gravacao falhar (subtensao, pino WP ativo, chip ruim), desativa a
    // EEPROM automaticamente para nao bloquear os envios (usa a RAM).
    const int ENDERECO_TESTE = 31;
    byte original = lerEEPROM(ENDERECO_TESTE);
    if (!escreverEEPROM(ENDERECO_TESTE, 0x5A) || lerEEPROM(ENDERECO_TESTE) != 0x5A) {
        Serial.println("AVISO: EEPROM respondeu em 0x50 mas falhou no autoteste de escrita (0x5A). Usando RAM.");
        return false;
    }
    if (!escreverEEPROM(ENDERECO_TESTE, 0xA5) || lerEEPROM(ENDERECO_TESTE) != 0xA5) {
        Serial.println("AVISO: EEPROM respondeu em 0x50 mas falhou no autoteste de escrita (0xA5). Usando RAM.");
        return false;
    }
    escreverEEPROM(ENDERECO_TESTE, original);
    return true;
}

bool dataHoraValida(const DateTime &dt) {
    return dt.year() >= 2025 && dt.year() <= 2099
        && dt.month() >= 1 && dt.month() <= 12
        && dt.day() >= 1 && dt.day() <= 31
        && dt.hour() <= 23 && dt.minute() <= 59 && dt.second() <= 59;
}

// Compativel tanto com DS3231 (flag OSF no registrador 0x0F via rtc.lostPower())
// quanto com DS1307 / TinyRTC HW-111 (bit 7 CH = Clock Halt no registrador 0x00).
bool rtcParadoOuSemHora() {
    Wire.beginTransmission(ENDERECO_RTC_I2C);
    Wire.write(0x00);
    if (Wire.endTransmission(false) == 0 && Wire.requestFrom(ENDERECO_RTC_I2C, 1) == 1) {
        byte regSegundos = Wire.read();
        if ((regSegundos & 0x80) != 0) {
            return true; // Oscilador parado (tipico de DS1307 novo ou sem bateria)
        }
    }
    DateTime agora = rtc.now();
    if (!dataHoraValida(agora)) {
        return true;
    }
    return rtc.lostPower();
}

void sincronizarRtcViaNTP() {
    if (WiFi.status() != WL_CONNECTED) return;

    // Fuso America/Fortaleza (UTC-3, sem horario de verao) - mesmo do backend
    configTime(-3 * 3600, 0, "a.st1.ntp.br", "pool.ntp.org", "time.nist.gov");
    struct tm infoTempo;
    if (!getLocalTime(&infoTempo, 5000)) {
        Serial.println("NTP: servidor de hora indisponivel no momento (mantendo relogio atual).");
        return;
    }

    DateTime horaNtp(
        infoTempo.tm_year + 1900,
        infoTempo.tm_mon + 1,
        infoTempo.tm_mday,
        infoTempo.tm_hour,
        infoTempo.tm_min,
        infoTempo.tm_sec
    );

    if (!rtcDisponivel) {
        Serial.printf("Hora atual via NTP (sem RTC ativo): %04d-%02d-%02d %02d:%02d:%02d\n",
            horaNtp.year(), horaNtp.month(), horaNtp.day(),
            horaNtp.hour(), horaNtp.minute(), horaNtp.second());
        return;
    }

    DateTime horaRtc = rtc.now();
    bool precisaAjustar = !dataHoraValida(horaRtc) || rtcParadoOuSemHora()
        || labs((long)horaNtp.unixtime() - (long)horaRtc.unixtime()) > 60;

    if (precisaAjustar) {
        rtc.adjust(horaNtp);
        delay(10);
        DateTime conferido = rtc.now();
        if (dataHoraValida(conferido) &&
            labs((long)horaNtp.unixtime() - (long)conferido.unixtime()) <= 15) {
            Serial.printf("RTC sincronizado via NTP (UTC-3): %04d-%02d-%02d %02d:%02d:%02d\n",
                conferido.year(), conferido.month(), conferido.day(),
                conferido.hour(), conferido.minute(), conferido.second());
        } else {
            Serial.println("AVISO: RTC em 0x68 nao aceitou o ajuste de hora (DS1307 precisa de VCC em 5V/VIN). Desativando registrado_em; o servidor definira o horario.");
            rtcDisponivel = false;
        }
    } else {
        Serial.printf("RTC conferido com NTP (UTC-3): %04d-%02d-%02d %02d:%02d:%02d\n",
            horaRtc.year(), horaRtc.month(), horaRtc.day(),
            horaRtc.hour(), horaRtc.minute(), horaRtc.second());
    }
}

void inicializarSensores() {
    Wire.begin(SDA_PIN, SCL_PIN);

    // Deteccao automatica do globo negro: tenta primeiro o AHT10 isolado no
    // segundo barramento I2C por hardware (Wire1: SDA=25, SCL=33 a 50 kHz),
    // com ate 3 tentativas rapidas para tolerar tempo de subida da fonte.
    // Nas estacoes antigas (sem AHT10 no Wire1), desliga o Wire1 e usa o
    // DHT22 no GPIO 4 automaticamente como fallback.
    Wire1.begin(GLOBO_SDA_PIN, GLOBO_SCL_PIN, GLOBO_I2C_CLOCK_HZ);
    Wire1.setTimeOut(50);
    for (int tentativa = 0; tentativa < 3 && !ahtGloboDisponivel; tentativa++) {
        delay(50);
        if (ahtGlobo.begin(&Wire1)) {
            Wire1.setClock(GLOBO_I2C_CLOCK_HZ);
            ahtGloboDisponivel = true;
        }
    }

    if (ahtGloboDisponivel) {
        Serial.printf("Globo negro: AHT10 encontrado no Wire1 (SDA=%d, SCL=%d, clock=%lu Hz).\n",
            GLOBO_SDA_PIN, GLOBO_SCL_PIN, GLOBO_I2C_CLOCK_HZ);
    } else {
        Wire1.end();
        dht.begin();
        Serial.printf("Globo negro: AHT10 nao encontrado no Wire1 (SDA=%d, SCL=%d). Usando DHT22 no GPIO %d (fallback).\n",
            GLOBO_SDA_PIN, GLOBO_SCL_PIN, DHT_PIN);
    }

    byte enderecoDetectado = 0;
    byte chipId = identificarChipBmx(0x76);
    if (chipId != 0) {
        enderecoDetectado = 0x76;
    } else {
        chipId = identificarChipBmx(0x77);
        if (chipId != 0) enderecoDetectado = 0x77;
    }

    if (chipId == 0x60) {
        bmeDisponivel = bme.begin(enderecoDetectado);
        bmeSaudavel = bmeDisponivel;
        Serial.println(bmeDisponivel ? "BME280 encontrado no Wire principal (ambiente + pressao/altitude)." : "BME280 detectado (chip ID) mas falhou ao iniciar a biblioteca.");
    } else if (chipId == 0x58) {
        bmpDisponivel = bmp.begin(enderecoDetectado);
        Serial.println(bmpDisponivel ? "BMP280 encontrado no Wire principal (pressao/altitude, sem umidade)." : "BMP280 detectado (chip ID) mas falhou ao iniciar a biblioteca.");
    } else {
        Serial.println("Nenhum sensor BME280/BMP280 detectado no barramento I2C principal (21/22).");
    }

    if (aht.begin(&Wire)) {
        ahtDisponivel = true;
        ahtSaudavel = true;
        Serial.println("AHT10/AHT21 de ambiente encontrado no Wire principal (21/22, backup do BME280).");
    } else {
        Serial.println("AHT10/AHT21 de ambiente nao encontrado no Wire principal (21/22).");
    }

    if (sht4.begin()) {
        sht4Disponivel = true;
        sht4Saudavel = true;
        sht4.setPrecision(SHT4X_HIGH_PRECISION);
        sht4.setHeater(SHT4X_NO_HEATER);
        Serial.println("SHT41 encontrado (0x44) - maior precisao, prioridade maxima para ambiente.");
    } else {
        Serial.println("SHT41 nao encontrado.");
    }

    if (ens160_addr52.begin()) {
        ens160 = &ens160_addr52;
        ens160Disponivel = true;
        ens160->setMode(ENS160_OPMODE_STD);
        Serial.println("ENS160 encontrado (0x52) - qualidade do ar (CO2eq/TVOC/AQI). O AHT21 deste modulo e detectado automaticamente pelo mesmo codigo do AHT10 (endereco 0x38 compartilhado).");
    } else if (ens160_addr53.begin()) {
        ens160 = &ens160_addr53;
        ens160Disponivel = true;
        ens160->setMode(ENS160_OPMODE_STD);
        Serial.println("ENS160 encontrado (0x53) - qualidade do ar (CO2eq/TVOC/AQI). O AHT21 deste modulo e detectado automaticamente pelo mesmo codigo do AHT10 (endereco 0x38 compartilhado).");
    } else {
        Serial.println("ENS160 nao encontrado.");
    }

#if SUPORTE_VEML7700
    if (veml.begin()) {
        vemlDisponivel = true;
        Serial.println("VEML7700 encontrado (0x10) - luminosidade em lux, prioridade sobre o LDR analogico.");
    } else {
        Serial.println("VEML7700 nao encontrado. Luminosidade sera lida via LDR analogico (0-100).");
    }
#else
    Serial.println("Luminosidade sera lida via LDR analogico (0-100).");
#endif

    rtcDisponivel = rtc.begin();
    if (rtcDisponivel) {
        Serial.println("RTC detectado no barramento I2C (0x68).");
        if (rtcParadoOuSemHora()) {
            Serial.println("RTC sem hora valida ou oscilador parado: ajustando provisoriamente pelo horario de compilacao (NTP corrige apos o WiFi).");
            rtc.adjust(DateTime(F(__DATE__), F(__TIME__)));
            delay(10);
        }
        DateTime leituraTesteRtc = rtc.now();
        if (dataHoraValida(leituraTesteRtc)) {
            Serial.printf("Hora lida do RTC no boot: %04d-%02d-%02d %02d:%02d:%02d\n",
                leituraTesteRtc.year(), leituraTesteRtc.month(), leituraTesteRtc.day(),
                leituraTesteRtc.hour(), leituraTesteRtc.minute(), leituraTesteRtc.second());
        } else {
            Serial.printf("AVISO: RTC retornou data invalida (%04d-%02d-%02d %02d:%02d:%02d). Verifique se o VCC do modulo DS1307/HW-111 esta em 5V/VIN. Desativando registrado_em.\n",
                leituraTesteRtc.year(), leituraTesteRtc.month(), leituraTesteRtc.day(),
                leituraTesteRtc.hour(), leituraTesteRtc.minute(), leituraTesteRtc.second());
            rtcDisponivel = false;
        }
    } else {
        Serial.println("RTC nao encontrado. O horario da leitura sera definido pelo servidor ao receber (registrado_em nao sera enviado pelo firmware).");
    }

    eepromDisponivel = detectarEeprom();
    Serial.println(eepromDisponivel ? "EEPROM AT24C32 validada com sucesso (0x50)." : "EEPROM nao encontrada ou inativa (envio direto via RAM).");

    if (!sht4Disponivel && !bmeDisponivel && !ahtDisponivel) {
        Serial.printf("INFO: sem sensor dedicado de temp/umidade do ar no Wire (21/22). Temperatura/umidade do ar usara %s como fallback.\n",
            ahtGloboDisponivel ? "AHT10 (globo negro / Wire1)" : "DHT22 (globo negro)");
    }

    analogReadResolution(12);
    analogSetAttenuation(ADC_11db);

    if (BIRUTA_INSTALADA) {
        Serial.printf("Biruta habilitada no GPIO %d.\n", DIRECAO_VENTO_PIN);
    } else {
        Serial.println("Biruta desativada (BIRUTA_INSTALADA = false; dir_vento nao sera enviado).");
    }
}

//====================================================
// LEITURA DO GLOBO NEGRO (AHT10 no Wire1 ou DHT22 no GPIO 4)
//====================================================
void lerGloboNegro(float &temperatura, float &umidade) {
    temperatura = NAN;
    umidade = NAN;

    if (ahtGloboDisponivel) {
        sensors_event_t evUmidGlobo, evTempGlobo;
        if (ahtGlobo.getEvent(&evUmidGlobo, &evTempGlobo)) {
            temperatura = evTempGlobo.temperature;
            umidade = evUmidGlobo.relative_humidity;
        } else {
            // Recuperacao automatica caso ruido no cabo do globo negro trave o AHT10
            Serial.println("AVISO: falha I2C ao ler AHT10 (Wire1). Reinicializando barramento do globo negro...");
            Wire1.end();
            delay(10);
            Wire1.begin(GLOBO_SDA_PIN, GLOBO_SCL_PIN, GLOBO_I2C_CLOCK_HZ);
            Wire1.setTimeOut(50);
            delay(20);
            if (ahtGlobo.begin(&Wire1)) {
                Wire1.setClock(GLOBO_I2C_CLOCK_HZ);
            }
        }
        return;
    }

    temperatura = dht.readTemperature();
    umidade = dht.readHumidity();
}

//====================================================
// LEITURA DE AMBIENTE COM REDUNDANCIA EM TEMPO REAL
//====================================================
void lerAmbiente(float &temperatura, float &umidade, float globoTempJaLido, float globoUmidJaLido) {
    temperatura = NAN;
    umidade = NAN;
    String fonteEscolhida = "nenhuma";

    if (sht4Disponivel) {
        sensors_event_t evUmidSht, evTempSht;
        sht4.getEvent(&evUmidSht, &evTempSht);

        if (faixaValida(evTempSht.temperature, TEMP_MIN_VALIDA, TEMP_MAX_VALIDA) &&
            faixaValida(evUmidSht.relative_humidity, UMIDADE_MIN_VALIDA, UMIDADE_MAX_VALIDA)) {
            temperatura = evTempSht.temperature;
            umidade = evUmidSht.relative_humidity;
            fonteEscolhida = "SHT41";
            sht4Saudavel = true;
        } else {
            if (sht4Saudavel) {
                Serial.println("AVISO: SHT41 parou de responder corretamente. Alternando para sensor de backup.");
            }
            sht4Saudavel = false;
        }
    }

    if (isnan(temperatura) && bmeDisponivel) {
        float t = bme.readTemperature();
        float u = bme.readHumidity();

        if (faixaValida(t, TEMP_MIN_VALIDA, TEMP_MAX_VALIDA) && faixaValida(u, UMIDADE_MIN_VALIDA, UMIDADE_MAX_VALIDA)) {
            temperatura = t;
            umidade = u;
            fonteEscolhida = "BME280";
            bmeSaudavel = true;
        } else {
            if (bmeSaudavel) {
                Serial.println("AVISO: BME280 parou de responder corretamente. Alternando para sensor de backup.");
            }
            bmeSaudavel = false;
        }
    }

    if (isnan(temperatura) && ahtDisponivel) {
        sensors_event_t evUmid, evTemp;
        aht.getEvent(&evUmid, &evTemp);

        if (faixaValida(evTemp.temperature, TEMP_MIN_VALIDA, TEMP_MAX_VALIDA) &&
            faixaValida(evUmid.relative_humidity, UMIDADE_MIN_VALIDA, UMIDADE_MAX_VALIDA)) {
            temperatura = evTemp.temperature;
            umidade = evUmid.relative_humidity;
            fonteEscolhida = "AHT10";
            ahtSaudavel = true;
        } else {
            ahtSaudavel = false;
        }
    }

    if (isnan(temperatura)) {
        if (faixaValida(globoTempJaLido, TEMP_MIN_VALIDA, TEMP_MAX_VALIDA) && faixaValida(globoUmidJaLido, UMIDADE_MIN_VALIDA, UMIDADE_MAX_VALIDA)) {
            temperatura = globoTempJaLido;
            umidade = globoUmidJaLido;
            fonteEscolhida = ahtGloboDisponivel ? "AHT10-Globo (fallback)" : "DHT22 (fallback)";
        }
    }

    if (fonteEscolhida != fonteAmbienteAtual) {
        Serial.printf("Fonte de ambiente: %s -> %s\n", fonteAmbienteAtual.c_str(), fonteEscolhida.c_str());
        trocasDeFonteAmbiente++;
        fonteAmbienteAtual = fonteEscolhida;
    }
}

//====================================================
// LEITURA DE PRESSAO/ALTITUDE (BME280 ou BMP280)
//====================================================
void lerPressaoAltitude(float &pressao, float &altitude) {
    pressao = NAN;
    altitude = NAN;

    if (bmeDisponivel && bmeSaudavel) {
        pressao = bme.readPressure() / 100.0F;
        altitude = bme.readAltitude(1013.25);
    } else if (bmpDisponivel) {
        pressao = bmp.readPressure() / 100.0F;
        altitude = bmp.readAltitude(1013.25);
    }

    if (!isnan(pressao) && !faixaValida(pressao, PRESSAO_MIN_VALIDA, PRESSAO_MAX_VALIDA)) {
        pressao = NAN;
        altitude = NAN;
    }
}

//====================================================
// LEITURA DE QUALIDADE DO AR (ENS160: CO2 equivalente, TVOC, AQI)
//====================================================
void lerQualidadeAr(float &co2, float &tvoc, float &aqi) {
    co2 = NAN;
    tvoc = NAN;
    aqi = NAN;

    if (!ens160Disponivel || ens160 == nullptr) return;

    ens160->measure(true);
    co2 = ens160->geteCO2();
    tvoc = ens160->getTVOC();
    aqi = ens160->getAQI();
}

float lerUV() {
    float tensao = (analogRead(UV_PIN) * 3.3) / 4095.0;
    float uv = tensao / 0.1;
    return max(0.0f, uv);
}

float lerLDR() {
#if SUPORTE_VEML7700
    if (vemlDisponivel) {
        return veml.readLux();
    }
#endif
    return map(analogRead(LDR_PIN), 0, 4095, 100, 0);
}

float lerDirecaoVento() {
    if (!BIRUTA_INSTALADA) {
        return NAN;
    }
    int valorAdc = analogRead(DIRECAO_VENTO_PIN);
    // Mapeamento linear base (0-4095 -> 0-359 graus). Quando instalar um modelo
    // especifico de divisor resistivo (ex.: SparkFun/Misol), ajuste as faixas aqui.
    return map(valorAdc, 0, 4095, 0, 359);
}

bool faixaValida(float valor, float minimo, float maximo) {
    return !isnan(valor) && valor >= minimo && valor <= maximo;
}

//====================================================
// COLETA DE UMA AMOSTRA (a cada 15 segundos)
//====================================================
void coletarAmostra() {
    const char *nomeSensorGlobo = ahtGloboDisponivel ? "AHT10 (globo negro)" : "DHT22 (globo negro)";
    float tempGloboNegro, umidGloboNegro;
    lerGloboNegro(tempGloboNegro, umidGloboNegro);

    if (isnan(tempGloboNegro) || isnan(umidGloboNegro)) {
        Serial.printf("Falha ao ler %s nesta amostra. Ignorando.\n", nomeSensorGlobo);
    } else if (!faixaValida(tempGloboNegro, TEMP_MIN_VALIDA, TEMP_MAX_VALIDA) ||
               !faixaValida(umidGloboNegro, UMIDADE_MIN_VALIDA, UMIDADE_MAX_VALIDA)) {
        Serial.printf("%s fora da faixa plausivel (temp=%.1f umid=%.1f). Descartando amostra.\n",
            nomeSensorGlobo, tempGloboNegro, umidGloboNegro);
        leiturasDescartadasFaixa++;
    } else if (!passaTesteDegrau(tempGloboNegro, ultimaTempGloboNegroValida)) {
        Serial.printf("%s reprovado no teste de degrau (variacao > %.1fC). Descartando amostra.\n",
            nomeSensorGlobo, DEGRAU_MAX_VARIACAO_C);
    } else {
        acTempGloboNegro.adicionar(tempGloboNegro);
        acUmidGloboNegro.adicionar(umidGloboNegro);
    }

    float tempAr, umidAr;
    lerAmbiente(tempAr, umidAr, tempGloboNegro, umidGloboNegro);
    if (!isnan(tempAr) && !passaTesteDegrau(tempAr, ultimaTempArValida)) {
        Serial.printf("Temperatura do ar reprovada no teste de degrau (variacao > %.1fC). Descartando amostra.\n", DEGRAU_MAX_VARIACAO_C);
    } else if (!isnan(tempAr)) {
        acTempAr.adicionar(tempAr);
        acUmidAr.adicionar(umidAr);
    } else {
        leiturasDescartadasFaixa++;
    }

    float pressao, altitude;
    lerPressaoAltitude(pressao, altitude);
    if (!isnan(pressao)) {
        acPressao.adicionar(pressao);
        acAltitude.adicionar(altitude);
    }

    float co2, tvoc, aqiLido;
    lerQualidadeAr(co2, tvoc, aqiLido);
    if (!isnan(co2)) {
        acCo2.adicionar(co2);
        acTvoc.adicionar(tvoc);
        acAqi.adicionar(aqiLido);
    }

    float uv = lerUV();
    if (faixaValida(uv, 0.0, UV_MAX_VALIDO)) {
        acUV.adicionar(uv);
    } else {
        leiturasDescartadasFaixa++;
    }

    acLDR.adicionar(lerLDR());

    if (BIRUTA_INSTALADA) {
        acDirecaoVento.adicionar(lerDirecaoVento());
    }

    Serial.printf("Amostra coletada (globo[%s]=%.1fC/%.1f%% [%d] | ambiente[%s]=%.1fC/%.1f%% | pressao=%.1f hPa)\n",
        ahtGloboDisponivel ? "AHT10-Wire1" : "DHT22",
        tempGloboNegro, umidGloboNegro, acTempGloboNegro.quantidade,
        fonteAmbienteAtual.c_str(), tempAr, umidAr,
        pressao);
}

//====================================================
// CALCULOS (Buffington)
//====================================================
float calcularPontoOrvalho(float temperatura, float umidade) {
    float a = 17.27, b = 237.7;
    float alpha = ((a * temperatura) / (b + temperatura)) + log(umidade / 100.0);
    return (b * alpha) / (a - alpha);
}

float calcularITGU(float temperatura, float umidade) {
    return temperatura + (0.36 * calcularPontoOrvalho(temperatura, umidade)) + 41.5;
}

float calcularITU(float temperatura, float umidade) {
    // Buffington et al. (1982) - formula especifica de ITU, amplamente
    // citada na literatura brasileira de bioclimatologia zootecnica
    // (bovinos leiteiros, semiarido/caatinga). Usa umidade relativa
    // diretamente, diferente da forma do ITGU (que usa ponto de orvalho).
    return (0.8 * temperatura) + ((umidade / 100.0) * (temperatura - 14.3)) + 46.3;
}

// Indice de Calor NOAA (regressao de Rothfusz) - foco em seguranca humana,
// diferente do ITGU/ITU (focados em conforto termico animal). A formula
// so e valida a partir de ~26.7C (80F); abaixo disso, a propria NOAA
// recomenda usar a temperatura do ar sem ajuste.
float calcularIndiceCalor(float temperatura, float umidade) {
    if (temperatura < 26.7) {
        return temperatura;
    }
    float T = temperatura * 9.0 / 5.0 + 32.0;
    float RH = umidade;
    float HI = -42.379 + (2.04901523 * T) + (10.14333127 * RH)
        - (0.22475541 * T * RH) - (0.00683783 * T * T) - (0.05481717 * RH * RH)
        + (0.00122874 * T * T * RH) + (0.00085282 * T * RH * RH)
        - (0.00000199 * T * T * RH * RH);
    float resultado = (HI - 32.0) * 5.0 / 9.0;

    // Protecao de seguranca: se por algum motivo o resultado sair de uma
    // faixa fisicamente plausivel, descarta em vez de mandar lixo pro banco.
    if (resultado < -50.0 || resultado > 100.0) {
        return NAN;
    }
    return resultado;
}

String classificarIndiceCalor(float indiceCalor) {
    if (isnan(indiceCalor)) return "";
    if (indiceCalor > 54.0) return "perigo_extremo";
    if (indiceCalor > 41.0) return "perigo";
    if (indiceCalor > 32.0) return "atencao_extrema";
    if (indiceCalor > 27.0) return "atencao";
    return "normal";
}

String classificar(float indice) {
    if (isnan(indice)) return "";
    if (indice > 78.0) return "perigo";
    if (indice > 72.0) return "alerta";
    return "normal";
}

//====================================================
// EEPROM - LEITURA/ESCRITA COM ACK POLLING (AT24C32 / 24C32N, endereco 0x50)
//====================================================
const byte ASSINATURA_EEPROM_1 = 0xA5;
const byte ASSINATURA_EEPROM_2 = 0x5A;

bool escreverEEPROM(int endereco, byte valor) {
    if (!aguardarEepromPronta()) return false;

    Wire.beginTransmission(ENDERECO_EEPROM_I2C);
    Wire.write((endereco >> 8) & 0xFF);
    Wire.write(endereco & 0xFF);
    Wire.write(valor);
    if (Wire.endTransmission() != 0) return false;

    // Aguarda o ciclo interno de gravacao por ACK polling (t_WR pode chegar a
    // 10 ms no 24C32N; o antigo delay(5) fixo perdia bytes e corrompia registros).
    return aguardarEepromPronta();
}

byte lerEEPROM(int endereco) {
    if (!aguardarEepromPronta()) return 0xFF;

    Wire.beginTransmission(ENDERECO_EEPROM_I2C);
    Wire.write((endereco >> 8) & 0xFF);
    Wire.write(endereco & 0xFF);
    if (Wire.endTransmission() != 0) return 0xFF;

    Wire.requestFrom(ENDERECO_EEPROM_I2C, 1);
    return Wire.available() ? Wire.read() : 0xFF;
}

void salvarControleEEPROM() {
    // Corrige bug anterior: so 1 byte de endereco era enviado (a AT24C32 exige 2),
    // gravando os ponteiros da fila no lugar errado. Agora grava byte a byte com
    // endereco completo + assinatura de integridade.
    escreverEEPROM(0, (totalRegistros >> 8) & 0xFF);
    escreverEEPROM(1, totalRegistros & 0xFF);
    escreverEEPROM(2, (proximoRegistro >> 8) & 0xFF);
    escreverEEPROM(3, proximoRegistro & 0xFF);
    escreverEEPROM(4, ASSINATURA_EEPROM_1);
    escreverEEPROM(5, ASSINATURA_EEPROM_2);
}

void carregarControleEEPROM() {
    byte sig1 = lerEEPROM(4);
    byte sig2 = lerEEPROM(5);
    totalRegistros = (lerEEPROM(0) << 8) | lerEEPROM(1);
    proximoRegistro = (lerEEPROM(2) << 8) | lerEEPROM(3);

    if (sig1 != ASSINATURA_EEPROM_1 || sig2 != ASSINATURA_EEPROM_2
        || totalRegistros > MAX_REGISTROS || totalRegistros < 0
        || proximoRegistro >= MAX_REGISTROS || proximoRegistro < 0) {
        Serial.println("EEPROM nova ou com cabecalho antigo/invalido: inicializando fila limpa (0 pendentes).");
        totalRegistros = 0;
        proximoRegistro = 0;
        salvarControleEEPROM();
    }

    Serial.printf("Fila recuperada da EEPROM: %d registros pendentes.\n", totalRegistros);
}

uint32_t calcularChecksum(const RegistroMeteorologico &r) {
    const byte *dados = (const byte *)&r;
    int tamanhoSemChecksum = TAM_REGISTRO - sizeof(uint32_t);

    uint32_t soma = 0;
    for (int i = 0; i < tamanhoSemChecksum; i++) {
        soma = (soma * 31) + dados[i];
    }
    return soma;
}

void gravarRegistro(int indice, RegistroMeteorologico registro) {
    registro.checksum = calcularChecksum(registro);

    int endereco = ENDERECO_DADOS + (indice * TAM_REGISTRO);
    const byte *dados = (const byte *)&registro;
    for (int i = 0; i < TAM_REGISTRO; i++) {
        // So regrava bytes que mudaram (mais rapido e poupa a vida util da EEPROM)
        if (lerEEPROM(endereco + i) != dados[i]) {
            escreverEEPROM(endereco + i, dados[i]);
        }
    }
}

bool lerRegistro(int indice, RegistroMeteorologico &registro) {
    int endereco = ENDERECO_DADOS + (indice * TAM_REGISTRO);
    byte *dados = (byte *)&registro;
    for (int i = 0; i < TAM_REGISTRO; i++) {
        dados[i] = lerEEPROM(endereco + i);
    }

    return registro.checksum == calcularChecksum(registro);
}

//====================================================
// GRAVA A MEDIA DO CICLO (na EEPROM se disponivel, senao na RAM)
//====================================================
void gravarRegistroPendente() {
    // So pula o ciclo inteiro se NENHUM sensor conseguiu nenhuma leitura
    // valida - antes, um sensor especifico com falha (ex: UV com contato
    // instavel) descartava tambem temperatura/umidade/ITGU/pressao que
    // estavam funcionando bem, perdendo dados bons por causa de um sensor
    // ruim.
    bool nenhumaAmostraValida = acTempGloboNegro.quantidade == 0
        && acTempAr.quantidade == 0
        && acPressao.quantidade == 0
        && acUV.quantidade == 0
        && acLDR.quantidade == 0
        && acCo2.quantidade == 0;

    if (nenhumaAmostraValida) {
        Serial.println("Nenhuma amostra acumulada em nenhum sensor. Pulando agregacao deste ciclo.");
        return;
    }

    RegistroMeteorologico registro = {};

    if (rtcDisponivel) {
        DateTime agora = rtc.now();
        if (dataHoraValida(agora)) {
            registro.ano = agora.year();
            registro.mes = agora.month();
            registro.dia = agora.day();
            registro.hora = agora.hour();
            registro.minuto = agora.minute();
            registro.segundo = agora.second();
        } else {
            Serial.println("AVISO: leitura invalida do RTC neste ciclo; o servidor definira registrado_em.");
        }
    }

    registro.tempGloboNegro = acTempGloboNegro.media();
    registro.umidGloboNegro = acUmidGloboNegro.media();
    registro.tempAr = acTempAr.media();
    registro.umidAr = acUmidAr.media();
    registro.pressao = acPressao.media();
    registro.altitude = acAltitude.media();
    registro.indiceUV = acUV.media();
    registro.luminosidade = acLDR.media();
    registro.co2 = acCo2.media();
    registro.tvoc = acTvoc.media();
    registro.aqi = acAqi.media();

    registro.ITGU = (!isnan(registro.tempGloboNegro) && !isnan(registro.umidGloboNegro))
        ? calcularITGU(registro.tempGloboNegro, registro.umidGloboNegro) : NAN;

    registro.ITU = (!isnan(registro.tempAr) && !isnan(registro.umidAr))
        ? calcularITU(registro.tempAr, registro.umidAr) : NAN;

    registro.indiceCalor = (!isnan(registro.tempAr) && !isnan(registro.umidAr))
        ? calcularIndiceCalor(registro.tempAr, registro.umidAr) : NAN;

    // Chuva acumulada nesse ciclo (le e zera o contador de pulsos validados)
    noInterrupts();
    unsigned long pulsosChuva = pulsosChuvaContador;
    pulsosChuvaContador = 0;
    interrupts();
    float chuvaCalculada = pulsosChuva * MM_POR_PULSO_CHUVA;
    if (faixaValida(chuvaCalculada, 0.0, CHUVA_MAX_MM_POR_CICLO)) {
        registro.chuvaMm = chuvaCalculada;
    } else {
        registro.chuvaMm = NAN;
        leiturasDescartadasFaixa++;
    }

    // Velocidade media do vento nesse ciclo de 30s (somente se anemometro instalado)
    if (ANEMOMETRO_INSTALADO) {
        noInterrupts();
        unsigned long pulsosVento = pulsosVentoContador;
        pulsosVentoContador = 0;
        interrupts();
        float segundosCiclo = INTERVALO_AGREGACAO_MS / 1000.0;
        registro.velVento = (pulsosVento / segundosCiclo) * CONSTANTE_ANEMOMETRO;
    } else {
        pulsosVentoContador = 0;
        registro.velVento = NAN;
    }
    registro.direcaoVento = BIRUTA_INSTALADA ? acDirecaoVento.media() : NAN;

    registro.enviado = ENVIO_PENDENTE;

    if (eepromDisponivel) {
        int indice = proximoRegistro;
        gravarRegistro(indice, registro);

        RegistroMeteorologico conferencia;
        if (lerRegistro(indice, conferencia)) {
            proximoRegistro = (proximoRegistro + 1) % MAX_REGISTROS;
            if (totalRegistros < MAX_REGISTROS) {
                totalRegistros++;
            }
            salvarControleEEPROM();
            Serial.printf("Registro persistido na fila EEPROM (indice %d). Total pendentes: %d\n", indice, totalRegistros);
        } else {
            Serial.println("ERRO: falha ao confirmar gravacao na EEPROM! Alternando automaticamente para envio via RAM.");
            eepromDisponivel = false;
            registroPendenteRAM = registro;
            registroPendenteRAMValido = true;
        }
    } else {
        if (registroPendenteRAMValido &&
            registroPendenteRAM.enviado == ENVIO_PENDENTE &&
            !isnan(registroPendenteRAM.chuvaMm) &&
            registroPendenteRAM.chuvaMm > 0.0f && !isnan(registro.chuvaMm)) {
            registro.chuvaMm += registroPendenteRAM.chuvaMm;
        }
        registroPendenteRAM = registro;
        registroPendenteRAMValido = true;
        Serial.println("Registro guardado no buffer RAM (sem EEPROM disponivel).");
    }

    acTempGloboNegro.limpar();
    acUmidGloboNegro.limpar();
    acTempAr.limpar();
    acUmidAr.limpar();
    acPressao.limpar();
    acAltitude.limpar();
    acUV.limpar();
    acLDR.limpar();
    acCo2.limpar();
    acTvoc.limpar();
    acAqi.limpar();
    acDirecaoVento.limpar();
}

//====================================================
// MONTA O JSON NO FORMATO ESPERADO PELA API LARAVEL
//====================================================
String montarJSON(const RegistroMeteorologico &r) {
    JsonDocument json;

    if (!isnan(r.tempGloboNegro)) json["temp_globo_negro"] = r.tempGloboNegro;
    if (!isnan(r.umidGloboNegro)) json["umid_globo_negro"] = r.umidGloboNegro;
    if (!isnan(r.tempAr)) json["temperatura_ar"] = r.tempAr;
    if (!isnan(r.umidAr)) json["umidade_ar"] = r.umidAr;
    if (!isnan(r.pressao)) json["pressao"] = r.pressao;
    if (!isnan(r.altitude)) json["altitude"] = r.altitude;
    if (!isnan(r.co2)) json["co2_ppm"] = r.co2;
    if (!isnan(r.tvoc)) json["tvoc_ppb"] = r.tvoc;
    if (!isnan(r.aqi)) json["aqi"] = (int)round(r.aqi);
    if (!isnan(r.indiceUV)) json["indice_uv"] = r.indiceUV;
    if (!isnan(r.luminosidade)) json["luminosidade"] = r.luminosidade;

    if (!isnan(r.ITGU)) {
        json["itgu"] = r.ITGU;
        json["itgu_classificacao"] = classificar(r.ITGU);
    }
    if (!isnan(r.ITU)) {
        json["itu"] = r.ITU;
        json["itu_classificacao"] = classificar(r.ITU);
    }
    if (!isnan(r.indiceCalor)) {
        json["indice_calor"] = r.indiceCalor;
        json["indice_calor_classificacao"] = classificarIndiceCalor(r.indiceCalor);
    }

    if (!isnan(r.chuvaMm)) json["chuva_mm"] = r.chuvaMm;
    if (!isnan(r.velVento)) json["vel_vento"] = r.velVento;
    if (!isnan(r.direcaoVento)) json["dir_vento"] = r.direcaoVento;
    json["tipo_agregacao"] = "agregado";

    // So envia registrado_em se a data for plenamente valida (data invalida do
    // RTC gerava HTTP 422 no Laravel e travava a fila para sempre).
    if (r.ano >= 2025 && r.ano <= 2099 && r.mes >= 1 && r.mes <= 12 &&
        r.dia >= 1 && r.dia <= 31 && r.hora <= 23 && r.minuto <= 59 && r.segundo <= 59) {
        char timestamp[20];
        snprintf(timestamp, sizeof(timestamp), "%04d-%02d-%02d %02d:%02d:%02d",
                 r.ano, r.mes, r.dia, r.hora, r.minuto, r.segundo);
        json["registrado_em"] = timestamp;
    }

    String saida;
    serializeJson(json, saida);
    return saida;
}

//====================================================
// ENVIO HTTP PARA UM DESTINO
//====================================================
bool enviarParaUmServidor(const char *url, const char *token, const String &json, String &status) {
    if (strlen(url) == 0 || strlen(token) == 0) {
        status = "nao configurado";
        return true;
    }

    HTTPClient http;
    WiFiClientSecure clienteSeguro;
    bool usarHttps = String(url).startsWith("https://");

    if (usarHttps) {
        clienteSeguro.setInsecure();
        http.begin(clienteSeguro, url);
    } else {
        http.begin(url);
    }

    http.setConnectTimeout(8000);
    http.setTimeout(60000);
    http.addHeader("Content-Type", "application/json");
    http.addHeader("X-API-Token", token);

    int codigo = http.POST(json);
    bool sucesso = codigo >= 200 && codigo < 300;

    status = sucesso
        ? ("HTTP " + String(codigo) + " OK")
        : ("erro: " + (codigo > 0 ? String(codigo) : http.errorToString(codigo)));

    Serial.printf("[%s] %s\n", url, status.c_str());
    if (!sucesso && codigo > 0) {
        Serial.printf("   Detalhe da resposta HTTP %d: %s\n", codigo, http.getString().c_str());
    }

    http.end();
    return sucesso;
}

//====================================================
// TENTA ENVIAR O REGISTRO PENDENTE MAIS ANTIGO
//====================================================
void tentarDrenarFila() {
    if (eepromDisponivel) {
        if (totalRegistros == 0) return;

        int indiceMaisAntigo = (proximoRegistro - totalRegistros + MAX_REGISTROS) % MAX_REGISTROS;

        RegistroMeteorologico registro;
        bool integro = lerRegistro(indiceMaisAntigo, registro);

        if (!integro) {
            Serial.printf("Registro no indice %d esta corrompido (checksum invalido). Descartando.\n", indiceMaisAntigo);
            registrosDescartadosChecksum++;
            totalRegistros--;
            salvarControleEEPROM();
            return;
        }

        if (registro.enviado == ENVIO_LEGADO_OK ||
            (registro.enviado & ENVIO_COMPLETO) == ENVIO_COMPLETO) {
            totalRegistros--;
            salvarControleEEPROM();
            return;
        }

        String json = montarJSON(registro);
        Serial.println("Tentando enviar registro pendente da fila (EEPROM)...");

        bool jaEnviouLocal = (registro.enviado & ENVIO_LOCAL_OK) != 0;
        bool sucessoLocal = jaEnviouLocal ||
            enviarParaUmServidor(servidorUrlLocal.c_str(), tokenLocal.c_str(), json, ultimoStatusLocal);

        bool jaEnviouProducao = (registro.enviado & ENVIO_PRODUCAO_OK) != 0;
        bool sucessoProducao = jaEnviouProducao ||
            enviarParaUmServidor(servidorUrlProducao.c_str(), tokenProducao.c_str(), json, ultimoStatusProducao);

        uint8_t novoStatus = registro.enviado;
        if (sucessoLocal) novoStatus |= ENVIO_LOCAL_OK;
        if (sucessoProducao) novoStatus |= ENVIO_PRODUCAO_OK;

        if ((novoStatus & ENVIO_COMPLETO) == ENVIO_COMPLETO) {
            registro.enviado = ENVIO_COMPLETO;
            gravarRegistro(indiceMaisAntigo, registro);
            totalRegistros--;
            salvarControleEEPROM();
            Serial.printf("Registro enviado com sucesso. Restam %d na fila.\n", totalRegistros);
        } else {
            if (novoStatus != registro.enviado) {
                registro.enviado = novoStatus;
                gravarRegistro(indiceMaisAntigo, registro);
            }
            Serial.println("Falha parcial/total no envio. Apenas o destino pendente sera retentado.");
        }
    } else {
        if (!registroPendenteRAMValido) return;

        String json = montarJSON(registroPendenteRAM);
        Serial.println("Tentando enviar registro pendente do buffer RAM...");

        bool jaEnviouLocal = (registroPendenteRAM.enviado & ENVIO_LOCAL_OK) != 0;
        bool sucessoLocal = jaEnviouLocal ||
            enviarParaUmServidor(servidorUrlLocal.c_str(), tokenLocal.c_str(), json, ultimoStatusLocal);

        bool jaEnviouProducao = (registroPendenteRAM.enviado & ENVIO_PRODUCAO_OK) != 0;
        bool sucessoProducao = jaEnviouProducao ||
            enviarParaUmServidor(servidorUrlProducao.c_str(), tokenProducao.c_str(), json, ultimoStatusProducao);

        if (sucessoLocal) registroPendenteRAM.enviado |= ENVIO_LOCAL_OK;
        if (sucessoProducao) registroPendenteRAM.enviado |= ENVIO_PRODUCAO_OK;

        if ((registroPendenteRAM.enviado & ENVIO_COMPLETO) == ENVIO_COMPLETO) {
            registroPendenteRAMValido = false;
            Serial.println("Registro (RAM) enviado com sucesso.");
        } else {
            Serial.println("Falha parcial/total no envio (RAM). Apenas o destino pendente sera retentado.");
        }
    }
}

//====================================================
// CONFIGURACAO (WiFi + Preferences)
//====================================================
void carregarConfiguracao() {
    preferencias.begin("estacao", false);
    servidorUrlLocal = preferencias.getString("server_local", "");
    tokenLocal = preferencias.getString("token_local", "");
    servidorUrlProducao = preferencias.getString("server_prod", "");
    tokenProducao = preferencias.getString("token_prod", "");
}

void configurarWiFi() {
    WiFiManager wm;
    wm.setConfigPortalTimeout(180);

    if (!wm.autoConnect("EstacaoMeteo-Config")) {
        Serial.println("Falha ao conectar WiFi. Reiniciando em 3s...");
        delay(3000);
        ESP.restart();
    }

    Serial.print("WiFi conectado! Acesse a pagina de administracao em: http://");
    Serial.println(WiFi.localIP());
}

//====================================================
// PAGINA DE ADMINISTRACAO
//====================================================
void configurarServidorAdmin() {
    servidorAdmin.on("/", HTTP_GET, []() {
        String html = "<!DOCTYPE html><html lang='pt-BR'><head><meta charset='UTF-8'>";
        html += "<meta name='viewport' content='width=device-width, initial-scale=1'>";
        html += "<title>Estacao Meteorologica - Config</title>";
        html += "<style>body{font-family:Arial,sans-serif;max-width:600px;margin:2rem auto;padding:0 1rem;background:#f4f4f4;}";
        html += ".card{background:#fff;border-radius:8px;padding:1.5rem;margin-bottom:1rem;box-shadow:0 1px 3px rgba(0,0,0,.1);}";
        html += "label{display:block;font-weight:bold;margin-top:1rem;font-size:.9rem;}";
        html += "input{width:100%;padding:.5rem;margin-top:.3rem;box-sizing:border-box;border:1px solid #ccc;border-radius:4px;}";
        html += "button{margin-top:1.5rem;padding:.7rem 1.5rem;background:#1f2937;color:#fff;border:none;border-radius:4px;cursor:pointer;}";
        html += ".status{font-size:.85rem;color:#555;}</style></head><body>";
        html += "<h1>Estacao Meteorologica &mdash; Administracao</h1>";

        html += "<div class='card status'><strong>Status atual</strong><br>";
        html += "IP: " + WiFi.localIP().toString() + "<br>";
        if (eepromDisponivel) {
            html += "Fila pendente (EEPROM): " + String(totalRegistros) + " / " + String(MAX_REGISTROS) + "<br>";
        } else {
            html += "Fila (RAM, sem EEPROM): " + String(registroPendenteRAMValido ? "1 pendente" : "vazia") + "<br>";
        }
        html += "Globo negro: " + String(ahtGloboDisponivel ? "AHT10 (Wire1 25/33)" : "DHT22 (GPIO4)") + "<br>";
        html += "Sensores (Wire 21/22): SHT41=" + String(sht4Disponivel ? "sim" : "nao");
        html += " | BME280=" + String(bmeDisponivel ? "sim" : "nao");
        html += " | BMP280=" + String(bmpDisponivel ? "sim" : "nao");
        html += " | AHT10(Amb)=" + String(ahtDisponivel ? "sim" : "nao");
        html += " | ENS160=" + String(ens160Disponivel ? "sim" : "nao");
        html += " | VEML7700=" + String(vemlDisponivel ? "sim" : "nao");
        html += " | RTC=" + String(rtcDisponivel ? "sim" : "nao");
        html += " | EEPROM=" + String(eepromDisponivel ? "sim" : "nao") + "<br>";
        html += "Fonte de ambiente atual: " + fonteAmbienteAtual + "<br>";
        html += "Descartes (faixa invalida): " + String(leiturasDescartadasFaixa) + "<br>";
        html += "Pulsos de ruido filtrados (chuva): " + String(pulsosChuvaRuidoDescartados) + "<br>";
        html += "Ultimo envio local: " + ultimoStatusLocal + "<br>";
        html += "Ultimo envio producao: " + ultimoStatusProducao + "</div>";

        html += "<form class='card' method='POST' action='/salvar'><strong>Servidores</strong>";
        html += "<label>URL do servidor LOCAL</label><input name='local_url' value='" + servidorUrlLocal + "'>";
        html += "<label>Token da estacao LOCAL</label><input name='local_token' value='" + tokenLocal + "'>";
        html += "<label>URL do servidor de PRODUCAO</label><input name='prod_url' value='" + servidorUrlProducao + "'>";
        html += "<label>Token da estacao de PRODUCAO</label><input name='prod_token' value='" + tokenProducao + "'>";
        html += "<button type='submit'>Salvar configuracao</button></form>";

        html += "</body></html>";
        servidorAdmin.send(200, "text/html; charset=utf-8", html);
    });

    servidorAdmin.on("/salvar", HTTP_POST, []() {
        servidorUrlLocal = servidorAdmin.arg("local_url");
        tokenLocal = servidorAdmin.arg("local_token");
        servidorUrlProducao = servidorAdmin.arg("prod_url");
        tokenProducao = servidorAdmin.arg("prod_token");

        preferencias.putString("server_local", servidorUrlLocal);
        preferencias.putString("token_local", tokenLocal);
        preferencias.putString("server_prod", servidorUrlProducao);
        preferencias.putString("token_prod", tokenProducao);

        servidorAdmin.sendHeader("Location", "/");
        servidorAdmin.send(303);
    });

    servidorAdmin.begin();
}
