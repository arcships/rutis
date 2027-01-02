ARG NODE
ARG PYTHON
FROM node:${NODE} AS node
WORKDIR /locked
COPY package.json package-lock.json ./
RUN npm ci --omit=dev --ignore-scripts --no-audit --no-fund

FROM python:${PYTHON}
COPY --from=node /usr/local/bin/node /usr/local/bin/node
COPY --from=node /usr/local/lib/node_modules/npm /usr/local/lib/node_modules/npm
COPY --from=node /locked/node_modules /locked/node_modules
RUN ln -s ../lib/node_modules/npm/bin/npm-cli.js /usr/local/bin/npm && \
    if test -f /etc/alpine-release; then apk add --no-cache gcc musl-dev binutils libstdc++; \
    else apt-get update && apt-get install -y --no-install-recommends gcc libc6-dev binutils libstdc++6; fi
