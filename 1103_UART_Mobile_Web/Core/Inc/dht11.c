#include "dht11.h"

void delay_us(uint32_t nus)
{
    uint32_t i;
    for(i = 0; i < nus; i++)
    {
        __NOP();__NOP();__NOP();__NOP();
    }
}

void delay_ms(uint32_t nms)
{
    HAL_Delay(nms);
}


//?????
void DHT11_IO_OUT(void)
{
    GPIO_InitTypeDef GPIO_InitStructure;
    GPIO_InitStructure.Mode=GPIO_MODE_OUTPUT_PP;
    GPIO_InitStructure.Pin=DHT11_PIN;
    GPIO_InitStructure.Speed=GPIO_SPEED_FREQ_HIGH;
    GPIO_InitStructure.Pull=GPIO_PULLUP;
    HAL_GPIO_Init(DHT11_PORT, &GPIO_InitStructure);
}

//?????
void DHT11_IO_IN(void)
{
    GPIO_InitTypeDef GPIO_InitStructure;
    GPIO_InitStructure.Pin = DHT11_PIN;
    GPIO_InitStructure.Mode = GPIO_MODE_INPUT;
    GPIO_InitStructure.Pull = GPIO_PULLUP;
    HAL_GPIO_Init(DHT11_PORT, &GPIO_InitStructure);
}


//DHT11初始化 
//返回0：初始化成功，1：失败
uint8_t DHT11_Init()
{
    __HAL_RCC_GPIOC_CLK_ENABLE();
    DHT11_IO_OUT();  // ?????????????
    DHT11_DQ_OUT(1);
    DHT11_Rst();
    return DHT11_Check();
}

//复位DHT11
void DHT11_Rst()	   
{                 
	DHT11_IO_OUT(); 	//SET OUTPUT
  DHT11_DQ_OUT(0); 	//拉低DQ
  delay_ms(20);    	//拉低至少18ms
  DHT11_DQ_OUT(1);	//DQ=1 
	delay_us(30);     //主机拉高20~40us
}

//等待DHT11的回应
//返回1:未检测到DHT11的存在
//返回0:存在
uint8_t DHT11_Check() 	   
{   
	uint8_t retry=0;
	DHT11_IO_IN();//SET INPUT	 
  while(DHT11_DQ_IN&&retry<100)//DHT11会拉低40~50us
	{
		retry++;
		delay_us(1);
	} 
	if(retry>=100) return 1;
	else retry=0;
  while(!DHT11_DQ_IN&&retry<100)//DHT11拉低后会再次拉高40~50us
	{
		retry++;
		delay_us(1);
	}
	if(retry>=100) return 1;	    
	return 0;
}

//从DHT11读取一个位
//返回值：1/0
uint8_t DHT11_Read_Bit(void) 			 
{
 	uint8_t retry=0;
	while(DHT11_DQ_IN&&retry<100)//等待变为低电平 12-14us 开始
	{
		retry++;
		delay_us(1);
	}
	retry=0;
	while(!DHT11_DQ_IN&&retry<100)//等待变高电平	 26-28us表示0,116-118us表示1
	{
		retry++;
		delay_us(1);
	}
	delay_us(40);//等待40us
	if(DHT11_DQ_IN)return 1;
	else return 0;		   
}

//从DHT11读取一个字节
//返回值：读到的数据
uint8_t DHT11_Read_Byte(void)    
{        
    uint8_t i,dat;
    dat=0;
	for (i=0;i<8;i++) 
	{
   		dat<<=1; 
	    dat|=DHT11_Read_Bit();
    }						    
    return dat;
}

//从DHT11读取一次数据
//temp:温度值(范围:-20~50°)
//humi:湿度值(范围:5%~95%)
//返回值：0,正常;1,读取失败
uint8_t DHT11_Read_Data(uint8_t *temp,uint8_t *humi)    
{        
 	uint8_t buf[5];
	uint8_t i;
	DHT11_Rst();
	if(DHT11_Check()==0)
	{
		for(i=0;i<5;i++)//读取5个字节数据
		{
			buf[i]=DHT11_Read_Byte();
		}
		if((buf[0]+buf[1]+buf[2]+buf[3])==buf[4])
		{
			*humi=buf[0];*(humi+1)=buf[1];
			*temp=buf[2];*(temp+1)=buf[3];
		}
		
	}else return 1;
	return 0;	    
}

	







