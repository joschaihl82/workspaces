################################################################################
# Automatically-generated file. Do not edit!
################################################################################

# Add inputs and outputs from these tool invocations to the build variables 
C_SRCS += \
../src/ezmpeg.c \
../src/ezmpeg_example.c 

C_DEPS += \
./src/ezmpeg.d \
./src/ezmpeg_example.d 

OBJS += \
./src/ezmpeg.o \
./src/ezmpeg_example.o 


# Each subdirectory must supply rules for building sources it contributes
src/%.o: ../src/%.c src/subdir.mk
	@echo 'Building file: $<'
	@echo 'Invoking: GCC C Compiler'
	gcc -O0 -g3 -Wall -c -fmessage-length=0 -MMD -MP -MF"$(@:%.o=%.d)" -MT"$@" -o "$@" "$<"
	@echo 'Finished building: $<'
	@echo ' '


clean: clean-src

clean-src:
	-$(RM) ./src/ezmpeg.d ./src/ezmpeg.o ./src/ezmpeg_example.d ./src/ezmpeg_example.o

.PHONY: clean-src

