#!/bin/bash

rm -rf build
cmake -B build && cmake --build build 
sudo cp build/bridge-helper /usr/local/bin/bridge-helper 
