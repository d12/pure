# Common environment for the hermeticity experiments (source inside the dev container).
export PGPASSWORD=password PGHOST=127.0.0.1 PGUSER=rails PGPORT=${PGPORT:-5432}
