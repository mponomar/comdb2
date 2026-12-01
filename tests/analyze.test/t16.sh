#!/usr/bin/env bash

function purge_stats
{
    ${CDB2SQL_EXE} ${CDB2_OPTIONS} ${DBNAME} default "truncate sqlite_stat1"
    ${CDB2SQL_EXE} ${CDB2_OPTIONS} ${DBNAME} default "truncate sqlite_stat4"
}
function count_stats 
{
    ${CDB2SQL_EXE} ${CDB2_OPTIONS} ${DBNAME} default "select count(*) from sqlite_stat1"
    ${CDB2SQL_EXE} ${CDB2_OPTIONS} ${DBNAME} default "select count(*) from sqlite_stat4"
}

function partitions_on
{
    ${CDB2SQL_EXE} -tabs ${CDB2_OPTIONS} --host $1 ${DBNAME} "exec procedure sys.cmd.send('partitions')" | grep -v SOURCE_ID
}

function master_host
{
    ${CDB2SQL_EXE} -tabs ${CDB2_OPTIONS} ${DBNAME} default "select host from comdb2_cluster where is_master='Y'"
}

# epoch of the master's next Truncate (rollout) event for t15
function truncate_epoch
{
    ${CDB2SQL_EXE} -tabs ${CDB2_OPTIONS} --host $1 ${DBNAME} "select epoch from comdb2_cron_events where name='Truncate' and type='t15'"
}

# PUT COUNTER only stores the counter: the master's logical cron polls it (cron_logical_idle_secs) and then
# runs the rollout asynchronously.  Wait until the master has rolled (its next Truncate event moved on from
# epoch $1) and every node has the new shard list, so the next insert goes to the new shard.
function wait_for_rollout
{
    local before=$1 master epoch node want got i
    master=$(master_host)
    for (( i = 0; i < 60; i++ )); do
        epoch=$(truncate_epoch ${master})
        [[ -n "$epoch" && "$epoch" != "$before" ]] && break
        sleep 1
    done
    [[ -n "$epoch" && "$epoch" != "$before" ]] || { echo "t15 did not roll out: Truncate epoch '$epoch'" >&2; exit 1; }

    want=$(partitions_on ${master})
    for node in ${CLUSTER:-$master}; do
        for (( i = 0; i < 60; i++ )); do
            got=$(partitions_on $node)
            [[ "$got" == "$want" ]] && break
            sleep 1
        done
        [[ "$got" == "$want" ]] || { echo "$node did not apply the t15 rollout" >&2; exit 1; }
    done
}

function setup_table {
${CDB2SQL_EXE} ${CDB2_OPTIONS} ${DBNAME} default "DROP TABLE IF EXISTS t15"
#create partitioned table
${CDB2SQL_EXE} ${CDB2_OPTIONS} ${DBNAME} default "CREATE TABLE t15(a int primary key) PARTITIONED BY MANUAL RETENTION 2 START 1"
#insert records before the rollout, so they land in the first shard
${CDB2SQL_EXE} ${CDB2_OPTIONS} ${DBNAME} default "INSERT INTO t15 SELECT * FROM generate_series(0,49999)"
#rollout; it used to come before the first insert and race it and the second one, so both inserts could
#land in the same shard
local before=$(truncate_epoch $(master_host))
${CDB2SQL_EXE} ${CDB2_OPTIONS} ${DBNAME} default "PUT COUNTER t15 INCREMENT"
wait_for_rollout "$before"
#insert more records -> after this both partitions should have records
${CDB2SQL_EXE} ${CDB2_OPTIONS} ${DBNAME} default "INSERT INTO t15 SELECT * FROM generate_series(50000, 99999)"
}


#test analyzing partitioned table
if [ -z "${CLUSTER}" ] ; then
    host=`${CDB2SQL_EXE} --tabs ${CDB2_OPTIONS} ${DBNAME} default "select host from comdb2_cluster"`
else
    host=`${CDB2SQL_EXE} --tabs ${CDB2_OPTIONS} ${DBNAME} default "select host from comdb2_cluster where is_master='N' limit 1"`
fi
setup_table
purge_stats
${CDB2SQL_EXE} ${CDB2_OPTIONS} --host ${host} ${DBNAME} <<EOF
exec procedure sys.cmd.send('setsqlattr analyze_empty_tables off')
ANALYZE t15
EOF

count_stats

#test analyzing again, so that backing up stats also gets checked
${CDB2SQL_EXE} ${CDB2_OPTIONS} --host ${host} ${DBNAME} <<EOF
exec procedure sys.cmd.send('setsqlattr analyze_empty_tables off')
ANALYZE t15
EOF

#test analyzeing individual shard
SHARDNAME=$(${CDB2SQL_EXE} -tabs ${CDB2_OPTIONS} ${DBNAME} default "select shardname from comdb2_timepartshards where name='t15' limit 1")
purge_stats
${CDB2SQL_EXE} ${CDB2_OPTIONS} --host ${host} ${DBNAME} "ANALYZE \"$SHARDNAME\""
count_stats
