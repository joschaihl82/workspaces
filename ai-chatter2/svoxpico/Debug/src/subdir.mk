################################################################################
# Automatically-generated file. Do not edit!
################################################################################

# Add inputs and outputs from these tool invocations to the build variables 
C_SRCS += \
../src/picoacph.c \
../src/picoapi.c \
../src/picobase.c \
../src/picocep.c \
../src/picoctrl.c \
../src/picodata.c \
../src/picodbg.c \
../src/picoextapi.c \
../src/picofftsg.c \
../src/picokdbg.c \
../src/picokdt.c \
../src/picokfst.c \
../src/picoklex.c \
../src/picoknow.c \
../src/picokpdf.c \
../src/picokpr.c \
../src/picoktab.c \
../src/picoos.c \
../src/picopal.c \
../src/picopam.c \
../src/picopr.c \
../src/picorsrc.c \
../src/picosa.c \
../src/picosig.c \
../src/picosig2.c \
../src/picospho.c \
../src/picotok.c \
../src/picotrns.c \
../src/picowa.c \
../src/svoxpico.c 

C_DEPS += \
./src/picoacph.d \
./src/picoapi.d \
./src/picobase.d \
./src/picocep.d \
./src/picoctrl.d \
./src/picodata.d \
./src/picodbg.d \
./src/picoextapi.d \
./src/picofftsg.d \
./src/picokdbg.d \
./src/picokdt.d \
./src/picokfst.d \
./src/picoklex.d \
./src/picoknow.d \
./src/picokpdf.d \
./src/picokpr.d \
./src/picoktab.d \
./src/picoos.d \
./src/picopal.d \
./src/picopam.d \
./src/picopr.d \
./src/picorsrc.d \
./src/picosa.d \
./src/picosig.d \
./src/picosig2.d \
./src/picospho.d \
./src/picotok.d \
./src/picotrns.d \
./src/picowa.d \
./src/svoxpico.d 

OBJS += \
./src/picoacph.o \
./src/picoapi.o \
./src/picobase.o \
./src/picocep.o \
./src/picoctrl.o \
./src/picodata.o \
./src/picodbg.o \
./src/picoextapi.o \
./src/picofftsg.o \
./src/picokdbg.o \
./src/picokdt.o \
./src/picokfst.o \
./src/picoklex.o \
./src/picoknow.o \
./src/picokpdf.o \
./src/picokpr.o \
./src/picoktab.o \
./src/picoos.o \
./src/picopal.o \
./src/picopam.o \
./src/picopr.o \
./src/picorsrc.o \
./src/picosa.o \
./src/picosig.o \
./src/picosig2.o \
./src/picospho.o \
./src/picotok.o \
./src/picotrns.o \
./src/picowa.o \
./src/svoxpico.o 


# Each subdirectory must supply rules for building sources it contributes
src/%.o: ../src/%.c src/subdir.mk
	@echo 'Building file: $<'
	@echo 'Invoking: GCC C Compiler'
	gcc -O0 -g3 -Wall -c -fmessage-length=0 -MMD -MP -MF"$(@:%.o=%.d)" -MT"$@" -o "$@" "$<"
	@echo 'Finished building: $<'
	@echo ' '


clean: clean-src

clean-src:
	-$(RM) ./src/picoacph.d ./src/picoacph.o ./src/picoapi.d ./src/picoapi.o ./src/picobase.d ./src/picobase.o ./src/picocep.d ./src/picocep.o ./src/picoctrl.d ./src/picoctrl.o ./src/picodata.d ./src/picodata.o ./src/picodbg.d ./src/picodbg.o ./src/picoextapi.d ./src/picoextapi.o ./src/picofftsg.d ./src/picofftsg.o ./src/picokdbg.d ./src/picokdbg.o ./src/picokdt.d ./src/picokdt.o ./src/picokfst.d ./src/picokfst.o ./src/picoklex.d ./src/picoklex.o ./src/picoknow.d ./src/picoknow.o ./src/picokpdf.d ./src/picokpdf.o ./src/picokpr.d ./src/picokpr.o ./src/picoktab.d ./src/picoktab.o ./src/picoos.d ./src/picoos.o ./src/picopal.d ./src/picopal.o ./src/picopam.d ./src/picopam.o ./src/picopr.d ./src/picopr.o ./src/picorsrc.d ./src/picorsrc.o ./src/picosa.d ./src/picosa.o ./src/picosig.d ./src/picosig.o ./src/picosig2.d ./src/picosig2.o ./src/picospho.d ./src/picospho.o ./src/picotok.d ./src/picotok.o ./src/picotrns.d ./src/picotrns.o ./src/picowa.d ./src/picowa.o ./src/svoxpico.d ./src/svoxpico.o

.PHONY: clean-src

