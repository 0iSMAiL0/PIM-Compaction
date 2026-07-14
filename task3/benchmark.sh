#!/bin/bash

# Output file
OUTPUT_FILE="results.csv"
echo "nr_dpus,batch_size,cpu_cold_ms,cpu_hot_ms,dpu_ms" > $OUTPUT_FILE

# Function to run test
run_test() {
    local DPUS=$1
    local BATCH=$2
    
    echo "  [Running] NR_DPUS=$DPUS, BATCH=$BATCH..."
    
    # Clean and Compile
    make clean > /dev/null 2>&1
    make NR_DPUS=$DPUS BATCH_SIZE=$BATCH NR_TASKLETS=8 > /dev/null 2>&1
    
    OUTPUT=$(./bin/host_code)
    
    CPU_COLD=$(echo "$OUTPUT" | grep "BASELINE Time:" | awk '{print $3}')
    CPU_HOT=$(echo "$OUTPUT" | grep "BASELINE Optimistic Time:" | awk '{print $4}')
    DPU_TIME=$(echo "$OUTPUT" | grep "DPU Time:" | awk '{print $3}')
    
    if [ -z "$CPU_COLD" ]; then CPU_COLD=0; fi
    if [ -z "$CPU_HOT" ]; then CPU_HOT=0; fi
    if [ -z "$DPU_TIME" ]; then DPU_TIME=0; fi

    echo "$DPUS,$BATCH,$CPU_COLD,$CPU_HOT,$DPU_TIME" >> $OUTPUT_FILE
}

# --- EXPERIMENT 1: SCALING (Fix Batch=32, Vary DPUs) ---
BATCH_FIXED=32
echo "=== Experiment 1: Scaling (Batch=$BATCH_FIXED) ==="
for DPUS in 1 2 4 8 16 32; do
    run_test $DPUS $BATCH_FIXED
done

# --- EXPERIMENT 2: BATCH SIZE SENSITIVITY ---
echo "=== Experiment 2: Batch Size Sensitivity ==="

# CHANGE: Added 8 and 16 to the list
for DPUS in 1 4 8 16; do
    for BATCH in 16 32 64 128 256; do
        # Optimization: Skip if we already ran this combination in Exp 1
        if [ "$BATCH" -eq "$BATCH_FIXED" ]; then continue; fi
        
        run_test $DPUS $BATCH
    done
done

echo "Done! Results saved to $OUTPUT_FILE"