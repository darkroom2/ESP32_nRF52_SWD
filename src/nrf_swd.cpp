/*
   Copyright (c) 2021 Aaron Christophel ATCnetz.de
   SPDX-License-Identifier: GPL-3.0-or-later
*/
#include "Arduino.h"
#include "defines.h"
#include "nrf_swd.h"
#include "swd.h"
#include "glitcher.h"
#include <driver/gpio.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <FS.h>
#include <SPIFFS.h>

bool is_connected = false;
long last_ack_check = 0;

#define ack_check_interval 1000

bool _task_write_flash = false;
bool _task_read_flash = false;
uint32_t _offset = 0;
uint32_t _file_size = 0;
String _filename = "";
volatile uint8_t _percent = 0;
volatile float _speed = 0;

nrf_info_struct nrf_ufcr;
bool new_info = false;
volatile bool erase_all_pending = false;
volatile bool erase_all_running = false;

void request_nrf_erase_all()
{
  if (!erase_all_running)
  {
    erase_all_pending = true;
  }
}

void process_swd_commands()
{
  if (erase_all_pending)
  {
    erase_all_pending = false;
    erase_all_running = true;
    nrf_erase_all();
    erase_all_running = false;
  }
}

uint32_t nrf_begin(bool muted)
{
  uint32_t temp = swd_init();
  nrf_abort_all();
  if (temp == 0x2ba01477)
  { //if core id is readable the connection is working
    is_connected = true;
    nrf_ufcr.connected = 1;
    if (nrf_read_lock_state())
    { //nRF is unlocked so we can talk to the debugging interface
      nrf_halt();
      nrf_read_ufcr();
      nrf_ufcr.connected = 2;
    }
  }
  else
  {
    is_connected = false;
    nrf_ufcr.connected = 0;
  }
  if (!muted)
    new_info = true;
  return temp;
}

uint8_t is_nrf_connected()
{
  return nrf_ufcr.connected;
}

void do_nrf_swd()
{
  if (is_connected)
  {
    if (_task_write_flash)
    {
      flash_file(_offset, _filename);
      _task_write_flash = false;
    }
    else if (_task_read_flash)
    {
      dump_flash_to_file(_offset, _file_size, _filename);
      _task_read_flash = false;
    }
  }
}

uint32_t nrf_read_port(bool APorDP, uint8_t address, bool muted)
{
  uint32_t temp = 0;
  if (APorDP)
    AP_Read(address, temp);
  else
    DP_Read(address, temp);
  DP_Read(DP_RDBUFF, temp);
  DP_Read(DP_RDBUFF, temp);
  if (!muted)
    Serial.printf("%s Read reg: 0x%02x : 0x%08lx\r\n", APorDP ? "AP" : "DP", address, (unsigned long)temp);
  return temp;
}

void nrf_write_port(bool APorDP, uint8_t address, uint32_t value)
{
  uint32_t temp = 0;
  if (APorDP)
    AP_Write(address, value);
  else
    DP_Write(address, value);
  DP_Read(DP_RDBUFF, temp);
  DP_Read(DP_RDBUFF, temp);
  Serial.printf("%s Write reg: 0x%02x : 0x%08lx\r\n", APorDP ? "AP" : "DP", address, (unsigned long)value);
}

void nrf_abort_all()
{
  nrf_write_port(0, DP_ABORT, 0x1e);
  nrf_write_port(0, DP_CTRLSTAT, 0x50000000);
}

void nrf_halt()
{
  AP_Write(AP_CSW, 0xa2000002);
  AP_Write(AP_TAR, 0xe000edf0);
  uint32_t retry = 500;
  while (retry--)
  {
    AP_Write(AP_DRW, 0xA05F0003);
    yield();
  }
}

void nrf_read_ufcr()
{
  nrf_ufcr.codepage_size = read_register(0x10000010);
  nrf_ufcr.codesize = read_register(0x10000014);
  nrf_ufcr.flash_size = nrf_ufcr.codepage_size * nrf_ufcr.codesize;
  Serial.printf("Flash size: %i\r\n", nrf_ufcr.flash_size);
  nrf_ufcr.config_id = read_register(0x1000005c);
  nrf_ufcr.device_id0 = read_register(0x10000060);
  nrf_ufcr.device_id1 = read_register(0x10000064);
  nrf_ufcr.info_part = read_register(0x10000100);
  nrf_ufcr.info_variant = read_register(0x10000104);
  nrf_ufcr.info_package = read_register(0x10000108);
  nrf_ufcr.sd_info_area = read_register(0x0000300C) & 0xffff;
  nrf_ufcr.ucir_lock = read_register(0x10001208);
}

uint32_t read_register(uint32_t address, bool muted)
{
  uint32_t temp = 0;
  bool state1 = AP_Write(AP_TAR, address);
  bool state2 = AP_Read(AP_DRW, temp);
  bool state3 = DP_Read(DP_RDBUFF, temp);
  bool state4 = DP_Read(DP_RDBUFF, temp);
  if (!muted)
    Serial.printf("%i%i%i%i Read Register: 0x%08lx : 0x%08lx\r\n", state1, state2, state3, state4, (unsigned long)address, (unsigned long)temp);
  return temp;
}

void write_register(uint32_t address, uint32_t value, bool muted)
{
  uint32_t temp = 0;
  bool state1 = AP_Write(AP_TAR, address);
  bool state2 = AP_Write(AP_DRW, value);
  bool state3 = DP_Read(DP_RDBUFF, temp);
  if (!muted)
    Serial.printf("%i%i%i Write Register: 0x%08lx : 0x%08lx\r\n", state1, state2, state3, (unsigned long)address, (unsigned long)value);
}

uint8_t write_flash(uint32_t address, uint32_t value)
{
  write_register(0x4001e504, 1);
  long timeout = millis();
  while (read_register(0x4001e400, true) != 1)
  {
    if(millis()-timeout>100)return 1;
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  write_register(address, value);
  while (read_register(0x4001e400, true) != 1)
  {
    if(millis()-timeout>100)return 1;
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  write_register(0x4001e504, 0);
  while (read_register(0x4001e400, true) != 1)
  {
    if(millis()-timeout>100)return 1;
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  return 0;
}

uint8_t erase_flash()
{
  write_register(0x4001e504, 2);
  long timeout = millis();
  while (read_register(0x4001e400, true) != 1)
  {
    if(millis()-timeout>100)return 1;
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  write_register(0x4001e50c, 1);
  timeout = millis();
  while (read_register(0x4001e400, true) != 1)
  {
    if(millis()-timeout>1000)return 1;
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  write_register(0x4001e504, 0);
  timeout = millis();
  while (read_register(0x4001e400, true) != 1)
  {
    if(millis()-timeout>100)return 1;
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  return 0;
}

uint8_t erase_page(uint32_t page)
{
  write_register(0x4001e504, 2);
  long timeout = millis();
  while (read_register(0x4001e400, true) != 1)
  {
    if(millis()-timeout>100)return 1;
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  write_register(0x4001e508, page);
  timeout = millis();
  while (read_register(0x4001e400, true) != 1)
  {
    if(millis()-timeout>500)return 1;
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  write_register(0x4001e504, 0);
  timeout = millis();
  while (read_register(0x4001e400, true) != 1)
  {
    if(millis()-timeout>100)return 1;
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  return 0;
}

uint8_t flash_file(uint32_t offset, String &path)
{
  File file;
  file = SPIFFS.open(path, "rb");
  if (file == 0)
  {
    return 1;
  }
  file.seek(0, SeekEnd);
  uint32_t file_size = file.position();
  file.seek(0, SeekSet);

  Serial.printf("Going to write %lu bytes to flash\r\n", (unsigned long)file_size);

  uint8_t buffer[4096] = {0x00};
  long millis_start = millis();

  for (int posi = 0; posi < file_size; posi += 4096)
  {
    uint32_t cur_len = (file_size - posi >= 4096) ? 4096 : file_size - posi;
    file.read(buffer, (size_t)cur_len);
    nrf_write_bank(posi + offset, (uint32_t *)&buffer, cur_len);
    _percent = (uint8_t)(((float)posi / (float)file_size) * 100);
  }

  file.close();
  _speed = (float)((float)(file_size / (float)(millis() - millis_start)));
  Serial.printf("Done flashing file, it took %ims speed: %.4fkbs\r\n", (int)(millis() - millis_start), _speed);
  return 0;
}

uint8_t dump_flash_to_file(uint32_t offset, uint32_t read_size, String &path)
{

  File file;
  file = SPIFFS.open(path, "wb");
  if (file == 0)
  {
    return 1;
  }

  Serial.printf("Going to read %lu bytes to file\r\n", (unsigned long)read_size);
  long millis_start = millis();

  uint8_t buffer[4096] = {0x00};

  for (int posi = 0; posi < read_size; posi += 4096)
  {
    uint32_t cur_len = (read_size - posi >= 4096) ? 4096 : read_size - posi;
    nrf_read_bank(posi + offset, (uint32_t *)&buffer, cur_len);
    file.write(buffer, (size_t)cur_len);
    _percent = (uint8_t)(((float)posi / (float)read_size) * 100);
  }

  file.close();
  _speed = (float)((float)(read_size / (float)(millis() - millis_start)));
  Serial.printf("Done reading file, it took %ims speed: %.4fkbs\r\n", (int)(millis() - millis_start), _speed);
  return 0;
}

uint8_t nrf_write_bank(uint32_t address, uint32_t buffer[], int size)
{
  if (!is_connected)
    return 1; // not connected to an nRF

  if (size > 4096)
    return 2; // buffer bigger then a bank

  uint32_t temp;

  write_register(0x4001e504, 1); // NVIC Enable writing
  long timeout = millis();
  while (read_register(0x4001e400, true) != 1)
  {
    if(millis()-timeout>100)return 3;
    vTaskDelay(pdMS_TO_TICKS(10));
  }

  AP_Write(AP_CSW, 0xa2000012);
  AP_Write(AP_TAR, address);

  for (int posi = 0; posi < size; posi += 4)
  {
    long end_micros = micros() + 400; //wait till writing of nRF memory is done without asking for ready state
    AP_Write(AP_DRW, buffer[posi / 4]);
    while (micros() < end_micros)
    {
      yield();
    };
  }

  AP_Write(AP_CSW, 0xa2000002);
  DP_Read(DP_RDBUFF, temp);
  DP_Read(DP_RDBUFF, temp);

  write_register(0x4001e504, 0); // NVIC Diasble writing
  timeout = millis();
  while (read_register(0x4001e400, true) != 1)
  {
    if(millis()-timeout>100)return 3;
    vTaskDelay(pdMS_TO_TICKS(10));
  }

  return 0;
}

uint8_t nrf_read_bank(uint32_t address, uint32_t buffer[], int size)
{
  if (!is_connected)
    return 1; // not connected to an nRF

  uint32_t temp;

  AP_Write(AP_CSW, 0xa2000012);
  AP_Write(AP_TAR, address);
  AP_Read(AP_DRW, temp);

  uint32_t curr_word = 0;
  for (int posi = 0; posi < size; posi += 4)
  {
    AP_Read(AP_DRW, curr_word);
    buffer[posi / 4] = curr_word;
  }

  AP_Write(AP_CSW, 0xa2000002);
  DP_Read(DP_RDBUFF, temp);
  DP_Read(DP_RDBUFF, temp);

  return 0;
}

#define PAGE_LEN 1024

uint32_t nrf_read_bank_bytes(uint32_t address, uint8_t buffer[], int size){
  uint32_t page = address / PAGE_LEN;
  int offset = address - (page * PAGE_LEN);
  int al_size = (offset + size > PAGE_LEN) ? PAGE_LEN - offset : size;

  Serial.printf("bank bytes: page:%lu, offset:%d size:%d al_size:%d\n", (unsigned long)page, offset, size, al_size);

  uint32_t al_buf[PAGE_LEN/4];
  nrf_read_bank(page * PAGE_LEN, al_buf, PAGE_LEN);

  for (int i=offset; i<offset+al_size; i++){
    buffer[i-offset] = ((uint8_t *)al_buf)[i];
  }

  return al_size;
}

void set_write_flash(uint32_t offset, String &path)
{
  _offset = offset;
  _filename = path;
  _percent = 0;
  _speed = 0;
  _task_write_flash = true;
}

void set_read_flash(uint32_t offset, uint32_t file_size, String &path)
{
  _offset = offset;
  _file_size = file_size;
  _filename = path;
  _percent = 0;
  _speed = 0;
  _task_read_flash = true;
}

bool get_task_flash(uint8_t *percent)
{
  if (_task_read_flash || _task_write_flash)
  {
    *percent = _percent;
    return true;
  }
  return false;
}

float get_last_speed()
{
  return _speed;
}

void set_new_main_info(bool state)
{
  new_info = state;
}

bool get_new_main_info()
{
  bool temp_new_info = new_info;
  new_info = false;
  return temp_new_info;
}

void get_new_main_info(nrf_info_struct *_nrf_ufcr)
{
  *_nrf_ufcr = nrf_ufcr;
}

void set_last_speed(float speed){
  _speed=speed;
}

/*
   NRF custom control port
   For handling low level reset or Protection Bits
*/
void nrf_port_selection(bool new_port)
{
  DP_Write(DP_SELECT, new_port ? 0x01000000 : 0x00); //Select AP
}

bool nrf_read_lock_state()
{
  uint32_t temp;
  nrf_port_selection(1);
  temp = nrf_read_port(1, AP_NRF_APPROTECTSTATUS, true);
  nrf_port_selection(0);
  return temp & 1;
}

void nrf_soft_reset()
{
  nrf_port_selection(1);
  nrf_write_port(1, AP_NRF_RESET, 1);
  vTaskDelay(pdMS_TO_TICKS(10));
  nrf_write_port(1, AP_NRF_RESET, 0);
  nrf_port_selection(0);
}

void nrf_power_cycle()
{
  pinMode(swd_clock_pin, OUTPUT);
  pinMode(swd_data_pin, OUTPUT);
  digitalWrite(swd_clock_pin, LOW);
  digitalWrite(swd_data_pin, LOW);
  set_power(LOW);

  vTaskDelay(pdMS_TO_TICKS(400));

  digitalWrite(swd_clock_pin, LOW);
  pinMode(swd_data_pin, INPUT_PULLUP);
  set_power(HIGH);
  vTaskDelay(pdMS_TO_TICKS(3));

  pinMode(swd_clock_pin, OUTPUT);
  digitalWrite(swd_clock_pin, LOW);
  pinMode(swd_data_pin, INPUT_PULLUP);
}

bool nrf_power_up_debug()
{
  uint32_t ctrlstat = 0;
  if (!DP_Write(DP_CTRLSTAT, 0x50000000))
  {
    Serial.println("ERROR: failed to write nRF DP CTRL/STAT");
    return false;
  }

  uint32_t start = millis();
  while ((uint32_t)(millis() - start) < 100)
  {
    if (!DP_Read(DP_CTRLSTAT, ctrlstat))
    {
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }

    if ((ctrlstat & 0xA0000000) == 0xA0000000)
    {
      Serial.printf("nRF DP debug power up acknowledged: 0x%08lx\r\n", (unsigned long)ctrlstat);
      return true;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }

  Serial.printf("ERROR: nRF DP debug power-up ACK timeout: CTRL/STAT=0x%08lx\r\n", (unsigned long)ctrlstat);
  return false;
}

void nrf_dump_ctrl_ap(const char *label)
{
  DP_Write(DP_SELECT, 0x010000F0);
  uint32_t idr = nrf_read_port(1, 0xFC, true);
  DP_Write(DP_SELECT, 0x01000000);

  uint32_t reset = nrf_read_port(1, AP_NRF_RESET, true);
  uint32_t eraseall = nrf_read_port(1, AP_NRF_ERASEALL, true);
  uint32_t erase_status = nrf_read_port(1, AP_NRF_ERASEALLSTATUS, true);
  uint32_t approtect = nrf_read_port(1, AP_NRF_APPROTECTSTATUS, true);

  uint32_t ctrlstat = 0;
  DP_Read(DP_CTRLSTAT, ctrlstat);
  DP_Read(DP_RDBUFF, ctrlstat);

  Serial.printf(
      "%s CTRL-AP: IDR=0x%08lx RESET=0x%08lx ERASEALL=0x%08lx ERASEALLSTATUS=0x%08lx APPROTECTSTATUS=0x%08lx\r\n",
      label,
      (unsigned long)idr,
      (unsigned long)reset,
      (unsigned long)eraseall,
      (unsigned long)erase_status,
      (unsigned long)approtect);
  Serial.printf(
      "%s DP CTRL/STAT=0x%08lx STICKYERR=%lu WDATAERR=%lu\r\n",
      label,
      (unsigned long)ctrlstat,
      (ctrlstat & 0x20UL) ? 1UL : 0UL,
      (ctrlstat & 0x08UL) ? 1UL : 0UL);
}

void nrf_erase_all()
{
  pinMode(NRF_POWER, OUTPUT);
  pinMode(swd_clock_pin, OUTPUT);
  pinMode(swd_data_pin, OUTPUT);

  digitalWrite(NRF_POWER, LOW);
  digitalWrite(swd_clock_pin, LOW);
  digitalWrite(swd_data_pin, LOW);
  vTaskDelay(pdMS_TO_TICKS(500));

  gpio_set_drive_capability((gpio_num_t)NRF_POWER, GPIO_DRIVE_CAP_3);
  digitalWrite(swd_clock_pin, LOW);
  pinMode(swd_data_pin, INPUT_PULLUP);
  digitalWrite(NRF_POWER, HIGH);
  delayMicroseconds(1000);

  swd_init();
  DP_Write(DP_ABORT, 0x0000001E);
  DP_Write(DP_CTRLSTAT, 0x50000000);

  uint32_t ctrlstat = 0;
  uint32_t ack_start = millis();
  while ((uint32_t)(millis() - ack_start) < 100)
  {
    DP_Read(DP_CTRLSTAT, ctrlstat);
    DP_Read(DP_RDBUFF, ctrlstat);
    if ((ctrlstat & 0xF0000000UL) == 0xF0000000UL)
      break;
    yield();
  }

  DP_Write(DP_SELECT, 0x01000000);

  nrf_port_selection(1);
  uint32_t approtect = nrf_read_port(1, AP_NRF_APPROTECTSTATUS, true);

  if (approtect & 1)
  {
    nrf_port_selection(0);
    AP_Write(AP_CSW, 0xA2000002);
    AP_Write(AP_TAR, 0xE000EDF0);
    AP_Write(AP_DRW, 0xA05F0003);
  }

  nrf_port_selection(1);
  nrf_write_port(1, AP_NRF_RESET, 1);
  nrf_write_port(1, AP_NRF_ERASEALL, 1);
  nrf_write_port(1, AP_NRF_RESET, 0);

  Serial.println("Force cold erase sequence complete; collecting diagnostics");
  nrf_dump_ctrl_ap("BEFORE ERASEALL");

  uint32_t erase_status = nrf_read_port(1, AP_NRF_ERASEALLSTATUS, true);
  Serial.printf("nRF CTRL-AP APPROTECTSTATUS=0x%08lx ERASEALLSTATUS=0x%08lx\r\n",
                (unsigned long)approtect, (unsigned long)erase_status);

  uint32_t start = millis();
  bool stuck = false;
  while (erase_status != 0)
  {
    if ((uint32_t)(millis() - start) >= 15000)
    {
      stuck = true;
      Serial.println("ERROR: nRF CTRL-AP ERASEALLSTATUS stuck at 1 for 15 seconds");
      break;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
    erase_status = nrf_read_port(1, AP_NRF_ERASEALLSTATUS, true);
  }

  if (stuck && (approtect & 1))
  {
    Serial.println("Trying NVMC ERASEALL fallback because APPROTECT is unprotected");
    nrf_port_selection(0);
    write_register(0x4001E504, 2, true);
    uint32_t ready_start = millis();
    while (read_register(0x4001E400, true) != 1 &&
           (uint32_t)(millis() - ready_start) < 100)
      vTaskDelay(pdMS_TO_TICKS(10));
    write_register(0x4001E50C, 1, true);
    ready_start = millis();
    while (read_register(0x4001E400, true) != 1 &&
           (uint32_t)(millis() - ready_start) < 15000)
      vTaskDelay(pdMS_TO_TICKS(10));
    write_register(0x4001E504, 0, true);
  }

  nrf_write_port(1, AP_NRF_ERASEALL, 0);
  nrf_write_port(1, AP_NRF_RESET, 1);
  vTaskDelay(pdMS_TO_TICKS(10));
  nrf_write_port(1, AP_NRF_RESET, 0);
  nrf_port_selection(0);

  nrf_power_cycle();
  nrf_begin();

  nrf_port_selection(1);
  nrf_dump_ctrl_ap("AFTER ERASEALL");
  nrf_port_selection(0);
}
/*
   NRF custom control port END
*/
