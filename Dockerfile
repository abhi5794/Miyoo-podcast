FROM --platform=linux/amd64 debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates curl xz-utils zip make gcc libc6-dev python3 ffmpeg \
    libsdl1.2-dev libsdl-ttf2.0-dev libcurl4-openssl-dev
# Toolchain lives outside /work so mounting the project does not hide it
COPY scripts/get-toolchain.sh /opt/tc/scripts/
RUN /opt/tc/scripts/get-toolchain.sh && rm /opt/tc/toolchain/tc.tar.xz
ENV TC=/opt/tc/toolchain/miyoomini-toolchain
WORKDIR /work
