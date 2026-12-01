# Entorno de construcción del port (fases 0-1 de docs/HOJA_DE_RUTA.md): Linux ARM64 en Colima, en el MacBook M3.
# El proyecto se monta en /work desde el disco externo; aquí solo viven las herramientas.
FROM debian:trixie-slim

RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates curl git make xz-utils \
        clang lld llvm ninja-build pkg-config cmake \
        libsdl3-dev libopus-dev libvpx-dev libzstd-dev libxxhash-dev \
        libvulkan-dev glslc spirv-tools \
    && rm -rf /var/lib/apt/lists/*

# uv (Python del proyecto: >= 3.14, lo instala uv). El entorno virtual y la caché van a un volumen de Docker
# (/opt/uv): el disco externo es exFAT y no admite los enlaces simbólicos de un venv.
ENV UV_INSTALL_DIR=/usr/local/bin \
    UV_CACHE_DIR=/opt/uv/cache \
    UV_PYTHON_INSTALL_DIR=/opt/uv/python \
    UV_PROJECT_ENVIRONMENT=/opt/uv/venv \
    UV_LINK_MODE=copy
RUN curl -LsSf https://astral.sh/uv/install.sh | sh && uv --version

WORKDIR /work/port
