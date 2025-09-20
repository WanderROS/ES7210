#include <Arduino.h>
#include <driver/i2s.h>
#include <esp_vad.h>
#include "es7210.h"
#include "pin_config.h"
#include "Arduino_GFX_Library.h"



#define VAD_SAMPLE_RATE_HZ 16000
#define VAD_FRAME_LENGTH_MS 30
#define VAD_BUFFER_LENGTH (VAD_FRAME_LENGTH_MS * VAD_SAMPLE_RATE_HZ / 1000)
#define I2S_CH I2S_NUM_1
#define RECORD_TIME_MS 3000
#define RECORD_BUFFER_SIZE (VAD_SAMPLE_RATE_HZ * RECORD_TIME_MS / 1000)

int16_t *vad_buff;
int16_t *record_buff;
vad_handle_t vad_inst;
size_t bytes_read;
bool recording = false;
int record_index = 0;

Arduino_XCA9554SWSPI *expander = new Arduino_XCA9554SWSPI(
  7,
  0,
  2,
  1,
  &Wire,
  0x20);

void setup() {

  Serial.begin(115200);
  Serial.printf("psram size : %d kb\r\n", ESP.getPsramSize() / 1024);
  Serial.printf("FLASH size : %d kb\r\n", ESP.getFlashChipSize() / 1024);
  
  // 初始化I2C
  Wire.begin(8, 18);
  Wire.setClock(100000); // 设置较低的I2C时钟频率
  
  // 扩展器电源控制
  expander->pinMode(3, OUTPUT);
  expander->digitalWrite(3, HIGH);
  delay(500); // 增加延时确保电源稳定
  
  // 扫描I2C设备
  Serial.println("Scanning I2C devices...");
  for (uint8_t addr = 0x40; addr <= 0x43; addr++) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0) {
      Serial.printf("Found ES7210 at address: 0x%02X\n", addr);
    }
  }

  uint32_t ret_val = ESP_OK;

  audio_hal_codec_config_t cfg = {
    .adc_input = AUDIO_HAL_ADC_INPUT_ALL,
    .codec_mode = AUDIO_HAL_CODEC_MODE_ENCODE,
    .i2s_iface = {
      .mode = AUDIO_HAL_MODE_SLAVE,
      .fmt = AUDIO_HAL_I2S_NORMAL,
      .samples = AUDIO_HAL_16K_SAMPLES,
      .bits = AUDIO_HAL_BIT_LENGTH_16BITS,
    },
  };

  // 检查ES7210是否存在
  Wire.beginTransmission(0x41);
  if (Wire.endTransmission() != 0) {
    Serial.println("ES7210 not found! Check connections.");
    while(1) delay(1000);
  }
  
  ret_val |= es7210_adc_init(&Wire, &cfg);
  ret_val |= es7210_adc_config_i2s(cfg.codec_mode, &cfg.i2s_iface);
  ret_val |= es7210_adc_set_gain(
    (es7210_input_mics_t)(ES7210_INPUT_MIC1 | ES7210_INPUT_MIC2),
    (es7210_gain_value_t)GAIN_30DB);
  ret_val |= es7210_adc_set_gain(
    (es7210_input_mics_t)(ES7210_INPUT_MIC3 | ES7210_INPUT_MIC4),
    (es7210_gain_value_t)GAIN_37_5DB);
  ret_val |= es7210_adc_ctrl_state(cfg.codec_mode, AUDIO_HAL_CTRL_START);



  i2s_config_t i2s_config = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX),
    .sample_rate = VAD_SAMPLE_RATE_HZ,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
    .channel_format = I2S_CHANNEL_FMT_ALL_LEFT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 8,
    .dma_buf_len = 64,
    .use_apll = false,
    .tx_desc_auto_clear = true,
    .fixed_mclk = 0,
    .mclk_multiple = I2S_MCLK_MULTIPLE_256,
    .bits_per_chan = I2S_BITS_PER_CHAN_16BIT,
    .chan_mask = (i2s_channel_t)(I2S_TDM_ACTIVE_CH0 | I2S_TDM_ACTIVE_CH1),
  };

  i2s_pin_config_t pin_config = { 0 };
  pin_config.bck_io_num = PIN_ES7210_BCLK;
  pin_config.ws_io_num = PIN_ES7210_LRCK;
  pin_config.data_in_num = PIN_ES7210_DIN;
  pin_config.mck_io_num = PIN_ES7210_MCLK;
  i2s_driver_install(I2S_CH, &i2s_config, 0, NULL);
  i2s_set_pin(I2S_CH, &pin_config);
  i2s_zero_dma_buffer(I2S_CH);
  // i2s_start(I2S_NUM_1);


  vad_inst = vad_create(VAD_MODE_0);
  vad_buff = (int16_t *)malloc(VAD_BUFFER_LENGTH * sizeof(short));
  record_buff = (int16_t *)malloc(RECORD_BUFFER_SIZE * sizeof(short));
  if (vad_buff == NULL || record_buff == NULL) {
    while (1) {
      Serial.println("Memory allocation failed!");
      delay(1000);
    }
  }
}

void loop() {
  i2s_read(I2S_CH, (char *)vad_buff, VAD_BUFFER_LENGTH * sizeof(short), &bytes_read, portMAX_DELAY);
  vad_state_t vad_state = vad_process(vad_inst, vad_buff, VAD_SAMPLE_RATE_HZ, VAD_FRAME_LENGTH_MS);
  
  if (vad_state == VAD_SPEECH && !recording) {
    Serial.println("Recording started...");
    recording = true;
    record_index = 0;
  }
  
  if (recording) {
    for (int i = 0; i < VAD_BUFFER_LENGTH && record_index < RECORD_BUFFER_SIZE; i++) {
      record_buff[record_index++] = vad_buff[i];
    }
    
    if (record_index >= RECORD_BUFFER_SIZE) {
      Serial.println("=== WAV HEX START ===");
      
      // WAV文件头(十六进制)
      Serial.print("52494646"); // "RIFF"
      uint32_t fileSize = 36 + RECORD_BUFFER_SIZE * 2;
      Serial.printf("%02X%02X%02X%02X", fileSize&0xFF, (fileSize>>8)&0xFF, (fileSize>>16)&0xFF, (fileSize>>24)&0xFF);
      Serial.print("57415645"); // "WAVE"
      Serial.print("666D7420"); // "fmt "
      Serial.print("10000000"); // fmtSize=16
      Serial.print("0100");     // audioFormat=1
      Serial.print("0100");     // channels=1
      Serial.print("803E0000"); // sampleRate=16000
      Serial.print("007D0000"); // byteRate=32000
      Serial.print("0200");     // blockAlign=2
      Serial.print("1000");     // bitsPerSample=16
      Serial.print("64617461"); // "data"
      uint32_t dataSize = RECORD_BUFFER_SIZE * 2;
      Serial.printf("%02X%02X%02X%02X", dataSize&0xFF, (dataSize>>8)&0xFF, (dataSize>>16)&0xFF, (dataSize>>24)&0xFF);
      
      // 音频数据(十六进制)
      for (int i = 0; i < RECORD_BUFFER_SIZE; i++) {
        Serial.printf("%02X%02X", record_buff[i]&0xFF, (record_buff[i]>>8)&0xFF);
      }
      
      Serial.println();
      Serial.println("=== WAV HEX END ===");
      recording = false;
    }
  }
  
  delay(5);
}