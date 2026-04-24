################################################################################
# Automatically-generated file. Do not edit!
################################################################################

# Add inputs and outputs from these tool invocations to the build variables 
CPP_SRCS += \
../src/amx.cpp \
../src/common-sdl.cpp \
../src/common-whisper.cpp \
../src/common.cpp \
../src/ggml-backend-reg.cpp \
../src/ggml-backend.cpp \
../src/ggml-cpu-aarch64.cpp \
../src/ggml-cpu-traits.cpp \
../src/ggml-cpu.cpp \
../src/ggml-opt.cpp \
../src/ggml-threading.cpp \
../src/gguf.cpp \
../src/llama-adapter.cpp \
../src/llama-arch.cpp \
../src/llama-batch.cpp \
../src/llama-chat.cpp \
../src/llama-context.cpp \
../src/llama-cparams.cpp \
../src/llama-grammar.cpp \
../src/llama-hparams.cpp \
../src/llama-impl.cpp \
../src/llama-kv-cache.cpp \
../src/llama-mmap.cpp \
../src/llama-model-loader.cpp \
../src/llama-model.cpp \
../src/llama-sampling.cpp \
../src/llama-vocab.cpp \
../src/llama.cpp \
../src/talk-llama.cpp \
../src/unicode-data.cpp \
../src/unicode.cpp \
../src/whisper.cpp 

C_SRCS += \
../src/ggml-alloc.c \
../src/ggml-cpu-quants.c \
../src/ggml-cpu2.c \
../src/ggml-quants.c \
../src/ggml.c 

CPP_DEPS += \
./src/amx.d \
./src/common-sdl.d \
./src/common-whisper.d \
./src/common.d \
./src/ggml-backend-reg.d \
./src/ggml-backend.d \
./src/ggml-cpu-aarch64.d \
./src/ggml-cpu-traits.d \
./src/ggml-cpu.d \
./src/ggml-opt.d \
./src/ggml-threading.d \
./src/gguf.d \
./src/llama-adapter.d \
./src/llama-arch.d \
./src/llama-batch.d \
./src/llama-chat.d \
./src/llama-context.d \
./src/llama-cparams.d \
./src/llama-grammar.d \
./src/llama-hparams.d \
./src/llama-impl.d \
./src/llama-kv-cache.d \
./src/llama-mmap.d \
./src/llama-model-loader.d \
./src/llama-model.d \
./src/llama-sampling.d \
./src/llama-vocab.d \
./src/llama.d \
./src/talk-llama.d \
./src/unicode-data.d \
./src/unicode.d \
./src/whisper.d 

C_DEPS += \
./src/ggml-alloc.d \
./src/ggml-cpu-quants.d \
./src/ggml-cpu2.d \
./src/ggml-quants.d \
./src/ggml.d 

OBJS += \
./src/amx.o \
./src/common-sdl.o \
./src/common-whisper.o \
./src/common.o \
./src/ggml-alloc.o \
./src/ggml-backend-reg.o \
./src/ggml-backend.o \
./src/ggml-cpu-aarch64.o \
./src/ggml-cpu-quants.o \
./src/ggml-cpu-traits.o \
./src/ggml-cpu.o \
./src/ggml-cpu2.o \
./src/ggml-opt.o \
./src/ggml-quants.o \
./src/ggml-threading.o \
./src/ggml.o \
./src/gguf.o \
./src/llama-adapter.o \
./src/llama-arch.o \
./src/llama-batch.o \
./src/llama-chat.o \
./src/llama-context.o \
./src/llama-cparams.o \
./src/llama-grammar.o \
./src/llama-hparams.o \
./src/llama-impl.o \
./src/llama-kv-cache.o \
./src/llama-mmap.o \
./src/llama-model-loader.o \
./src/llama-model.o \
./src/llama-sampling.o \
./src/llama-vocab.o \
./src/llama.o \
./src/talk-llama.o \
./src/unicode-data.o \
./src/unicode.o \
./src/whisper.o 


# Each subdirectory must supply rules for building sources it contributes
src/%.o: ../src/%.cpp src/subdir.mk
	@echo 'Building file: $<'
	@echo 'Invoking: GCC C++ Compiler'
	g++ -DWHISPER_BLAS=OFF -DGGML_USE_CPU=ON -DGGML_BLAS=OFF -DGGML_DNNL=OFF -O3 -ffast-math -march=native -fno-finite-math-only -g3 -Wall -c -fmessage-length=0 -MMD -MP -MF"$(@:%.o=%.d)" -MT"$@" -o "$@" "$<"
	@echo 'Finished building: $<'
	@echo ' '

src/%.o: ../src/%.c src/subdir.mk
	@echo 'Building file: $<'
	@echo 'Invoking: GCC C Compiler'
	gcc -DGGML_DNNL=OFF -DGGML_DNNL=OFF -DGGML_USE_CPU=ON -DWHISPER_BLAS=OFF -O3 -ffast-math -march=native -fno-finite-math-only -g3 -Wall -c -fmessage-length=0 -MMD -MP -MF"$(@:%.o=%.d)" -MT"$@" -o "$@" "$<"
	@echo 'Finished building: $<'
	@echo ' '


clean: clean-src

clean-src:
	-$(RM) ./src/amx.d ./src/amx.o ./src/common-sdl.d ./src/common-sdl.o ./src/common-whisper.d ./src/common-whisper.o ./src/common.d ./src/common.o ./src/ggml-alloc.d ./src/ggml-alloc.o ./src/ggml-backend-reg.d ./src/ggml-backend-reg.o ./src/ggml-backend.d ./src/ggml-backend.o ./src/ggml-cpu-aarch64.d ./src/ggml-cpu-aarch64.o ./src/ggml-cpu-quants.d ./src/ggml-cpu-quants.o ./src/ggml-cpu-traits.d ./src/ggml-cpu-traits.o ./src/ggml-cpu.d ./src/ggml-cpu.o ./src/ggml-cpu2.d ./src/ggml-cpu2.o ./src/ggml-opt.d ./src/ggml-opt.o ./src/ggml-quants.d ./src/ggml-quants.o ./src/ggml-threading.d ./src/ggml-threading.o ./src/ggml.d ./src/ggml.o ./src/gguf.d ./src/gguf.o ./src/llama-adapter.d ./src/llama-adapter.o ./src/llama-arch.d ./src/llama-arch.o ./src/llama-batch.d ./src/llama-batch.o ./src/llama-chat.d ./src/llama-chat.o ./src/llama-context.d ./src/llama-context.o ./src/llama-cparams.d ./src/llama-cparams.o ./src/llama-grammar.d ./src/llama-grammar.o ./src/llama-hparams.d ./src/llama-hparams.o ./src/llama-impl.d ./src/llama-impl.o ./src/llama-kv-cache.d ./src/llama-kv-cache.o ./src/llama-mmap.d ./src/llama-mmap.o ./src/llama-model-loader.d ./src/llama-model-loader.o ./src/llama-model.d ./src/llama-model.o ./src/llama-sampling.d ./src/llama-sampling.o ./src/llama-vocab.d ./src/llama-vocab.o ./src/llama.d ./src/llama.o ./src/talk-llama.d ./src/talk-llama.o ./src/unicode-data.d ./src/unicode-data.o ./src/unicode.d ./src/unicode.o ./src/whisper.d ./src/whisper.o

.PHONY: clean-src

