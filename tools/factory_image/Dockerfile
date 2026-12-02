# CI image for factory image packaging.
#
# The upstream build image does not ship dosfstools/mtools, which
# tools/factory_image/mk_fat_image.py needs to create and read back fat.img.
#
#   docker build -t bekencorp/armino-idk:1.5-factory tools/factory_image
#
FROM bekencorp/armino-idk:1.5

RUN apt-get update \
    && apt-get install -y --no-install-recommends dosfstools mtools \
    && rm -rf /var/lib/apt/lists/*
