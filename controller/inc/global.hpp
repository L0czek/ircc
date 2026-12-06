#ifndef __GLOBAL_HPP__
#define __GLOBAL_HPP__

#include "board.h"
#include "message_handler.hpp"
#include "charger.hpp"
#include "battery_test.hpp"
#include "output_voltage_regulator.hpp"
#include "aux_pwm_applet.hpp"

// Global objects
extern MessageHandler message_handler;
extern Charger* charger;
extern BatteryTest* battery_test;   // pack resistance measurement (power-service thread)
extern OutputVoltageRegulator* output_voltage_regulator;
extern AuxPwmApplet aux_pwm_applet;

#endif
