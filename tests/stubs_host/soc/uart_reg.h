#pragma once

// Регистры UART есть только у ESP32. Прошивка читает из них счётчик аппаратной
// очереди приёма, чтобы заметить заткнувшийся приёмник (uart_transport.cpp).
// На ПК такой очереди нет: счётчик всегда ноль, и приёмник «исправен».

#ifndef READ_PERI_REG
#define READ_PERI_REG(address) (0u)
#endif
#ifndef UART_STATUS_REG
#define UART_STATUS_REG(index) (0u)
#endif
#ifndef UART_RXFIFO_CNT_S
#define UART_RXFIFO_CNT_S 0
#endif
#ifndef UART_RXFIFO_CNT_V
#define UART_RXFIFO_CNT_V 0x3FFu
#endif
