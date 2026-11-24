/* Autonomous FreeRTOS hardware regression. Images, expected int8 scores and
 * model CRC come from the pinned TFLite fixture compiler. The FPGA holds the
 * model in immutable ROM; this program uploads only raw RGB images.
 * XSDB reads cnn_test_report after the task has completed all cases.
 */
#include "FreeRTOS.h"
#include "task.h"
#include "MBWB_CNN.h"
#include "xil_printf.h"
#include "xstatus.h"
#include "cnn_test_images.h"

typedef struct {
    u32 result, status, cycles, class_id;
    s32 scores[4];
    u32 irq_count;
} CnnCaseResult;
typedef struct {
    u32 magic, done, result, model_crc;
    u32 irq_count, case_count, cnn_id, reserved;
    CnnCaseResult cases[2*CNN_TEST_IMAGE_COUNT];
} CnnTestReport;
volatile CnnTestReport cnn_test_report;
static TaskHandle_t cnn_task_handle;
static volatile u32 irq_causes, irq_count;

static u32 model_crc32(void) {
    u32 crc=0xffffffffU;
    MBWB_CNN_Write(CNN_PARAM_ADDR,0);
    for(u32 i=0;i<CNN_CONSTANT_BYTES/4;i++) {
        u32 word=MBWB_CNN_Read(CNN_PARAM_DATA);
        for(u32 b=0;b<4;b++) {
            crc^=word&255U; word>>=8;
            for(u32 bit=0;bit<8;bit++) crc=(crc>>1)^(0xedb88320U & (0U-(crc&1U)));
        }
    }
    return ~crc;
}

static void cnn_isr(void *unused) {
    BaseType_t wake=pdFALSE;
    (void)unused;
    irq_causes=MBWB_CNN_Read(CNN_IRQ_STATUS);
    MBWB_CNN_Write(CNN_IRQ_STATUS,irq_causes);
    irq_count++;
    vTaskNotifyGiveFromISR(cnn_task_handle,&wake);
    portYIELD_FROM_ISR(wake);
}

static u32 load_image(u32 frame) {
    for(u32 i=0;i<CNN_INPUT_BYTES/4;i++)
        MBWB_CNN_Write(CNN_IMAGE+i*4,MBWB_CNN_Pack(&cnn_test_images[frame][i*4]));
    for(u32 i=0;i<CNN_INPUT_BYTES/4;i++)
        if(MBWB_CNN_Read(CNN_IMAGE+i*4)!=MBWB_CNN_Pack(&cnn_test_images[frame][i*4])) return 11;
    return 0;
}

static u32 infer(u32 use_irq, u32 frame, volatile CnnCaseResult *out) {
    TickType_t began=xTaskGetTickCount();
    u32 status, winner=0;
    MBWB_CNN_Write(CNN_IRQ_ENABLE,0);
    MBWB_CNN_Write(CNN_IRQ_STATUS,3);
    (void)ulTaskNotifyTake(pdTRUE,0);
    irq_causes=0;
    MBWB_CNN_Write(CNN_IRQ_ENABLE,use_irq ? 3 : 0);
    MBWB_CNN_Write(CNN_COMMAND,1);
    if(use_irq) {
        if(!ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(3000))) return 20;
        status=irq_causes<<1;
    } else {
        do {
            status=MBWB_CNN_Read(CNN_STATUS);
            if(xTaskGetTickCount()-began>pdMS_TO_TICKS(3000)) return 21;
            if(!(status&6)) vTaskDelay(1);
        } while(!(status&6));
    }
    out->status=MBWB_CNN_Read(CNN_STATUS);
    if((status&6)!=2) return 22;
    out->cycles=MBWB_CNN_Read(CNN_CYCLES);
    out->class_id=MBWB_CNN_Read(CNN_CLASS);
    for(u32 i=0;i<4;i++) out->scores[i]=(s32)MBWB_CNN_Read(CNN_LOGITS+i*4);
    out->irq_count=irq_count;
    MBWB_CNN_Write(CNN_IRQ_ENABLE,0);
    MBWB_CNN_Write(CNN_IRQ_STATUS,3);
    for(u32 i=0;i<4;i++) {
        if(out->scores[i]!=cnn_test_scores[frame][i]) return 23;
        if(cnn_test_scores[frame][i]>cnn_test_scores[frame][winner]) winner=i;
    }
    if(out->class_id!=winner) return 24;
    if(out->cycles!=17938797U) return 25;
    return 0;
}

static u32 self_test(void) {
    cnn_test_report.cnn_id=MBWB_CNN_Read(CNN_ID);
    if(cnn_test_report.cnn_id!=0x434e4e33U) return 1;
    if(xPortInstallInterruptHandler(MBWB_CNN_INTERRUPT_ID,cnn_isr,0)!=pdPASS) return 99;
    vPortEnableInterrupt(MBWB_CNN_INTERRUPT_ID);
    cnn_test_report.model_crc=model_crc32();
    if(cnn_test_report.model_crc!=CNN_TEST_MODEL_CRC32) return 12;
    for(u32 mode=0;mode<2;mode++) {
        for(u32 frame=0;frame<CNN_TEST_IMAGE_COUNT;frame++) {
            volatile CnnCaseResult *out=&cnn_test_report.cases[mode*CNN_TEST_IMAGE_COUNT+frame];
            u32 result=load_image(frame);
            if(!result) result=infer(mode,frame,out);
            out->result=result;
            cnn_test_report.case_count++;
            if(result) return result;
        }
    }
    if(irq_count!=CNN_TEST_IMAGE_COUNT) return 30;
    return 0;
}

static void cnn_task(void *unused) {
    (void)unused;
    cnn_test_report.magic=0x434e5433U;
    cnn_test_report.result=self_test();
    MBWB_CNN_Write(CNN_IRQ_ENABLE,0);
    cnn_test_report.irq_count=irq_count;
    /* Publish completion last, after all result fields are populated. */
    cnn_test_report.done=1;
    xil_printf("CNN FreeRTOS result=%lu cases=%lu interrupts=%lu report=%08lx\r\n",
        (unsigned long)cnn_test_report.result,(unsigned long)cnn_test_report.case_count,
        (unsigned long)cnn_test_report.irq_count,(unsigned long)&cnn_test_report);
    vTaskSuspend(0);
    for(;;) vTaskDelay(1);
}

int main(void) {
    MBWB_CNN_Write(CNN_IRQ_ENABLE,0);
    MBWB_CNN_Write(CNN_IRQ_STATUS,3);
    if(xTaskCreate(cnn_task,"cnn",1024,0,tskIDLE_PRIORITY+2,&cnn_task_handle)!=pdPASS) return 1;
    vTaskStartScheduler();
    return 2;
}
