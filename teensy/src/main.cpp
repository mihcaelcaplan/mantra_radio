// Teensy 4.1 hello world. The audio engine will be built here.
#include <Arduino.h>

void setup() {
  Serial.begin(115200);
}

void loop() {
  Serial.println("hello world");
  delay(1000);
}
