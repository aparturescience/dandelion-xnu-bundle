/* A Bison parser, made by GNU Bison 3.8.2.  */

/* Bison interface for Yacc-like parsers in C

   Copyright (C) 1984, 1989-1990, 2000-2015, 2018-2021 Free Software Foundation,
   Inc.

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program.  If not, see <https://www.gnu.org/licenses/>.  */

/* As a special exception, you may create a larger work that contains
   part or all of the Bison parser skeleton and distribute that work
   under terms of your choice, so long as that work isn't itself a
   parser generator using the skeleton or a modified version thereof
   as a parser skeleton.  Alternatively, if you modify or redistribute
   the parser skeleton itself, you may (at your option) remove this
   special exception, which will cause the skeleton and the resulting
   Bison output files to be licensed under the GNU General Public
   License without this special exception.

   This special exception was added by the Free Software Foundation in
   version 2.2 of Bison.  */

/* DO NOT RELY ON FEATURES THAT ARE NOT DOCUMENTED in the manual,
   especially those whose name start with YY_ or yy_.  They are
   private implementation details that can be changed or removed.  */

#ifndef YY_YY_PARSER_H_INCLUDED
# define YY_YY_PARSER_H_INCLUDED
/* Debug traces.  */
#ifndef YYDEBUG
# define YYDEBUG 0
#endif
#if YYDEBUG
extern int yydebug;
#endif

/* Token kinds.  */
#ifndef YYTOKENTYPE
# define YYTOKENTYPE
  enum yytokentype
  {
    YYEMPTY = -2,
    YYEOF = 0,                     /* "end of file"  */
    YYerror = 256,                 /* error  */
    YYUNDEF = 257,                 /* "invalid token"  */
    sySkip = 258,                  /* sySkip  */
    syRoutine = 259,               /* syRoutine  */
    sySimpleRoutine = 260,         /* sySimpleRoutine  */
    sySubsystem = 261,             /* sySubsystem  */
    syKernelUser = 262,            /* syKernelUser  */
    syKernelServer = 263,          /* syKernelServer  */
    syMsgOption = 264,             /* syMsgOption  */
    syUseSpecialReplyPort = 265,   /* syUseSpecialReplyPort  */
    syConsumeOnSendError = 266,    /* syConsumeOnSendError  */
    syMsgSeqno = 267,              /* syMsgSeqno  */
    syWaitTime = 268,              /* syWaitTime  */
    sySendTime = 269,              /* sySendTime  */
    syNoWaitTime = 270,            /* syNoWaitTime  */
    syNoSendTime = 271,            /* syNoSendTime  */
    syErrorProc = 272,             /* syErrorProc  */
    syServerPrefix = 273,          /* syServerPrefix  */
    syUserPrefix = 274,            /* syUserPrefix  */
    syServerDemux = 275,           /* syServerDemux  */
    syRCSId = 276,                 /* syRCSId  */
    syImport = 277,                /* syImport  */
    syUImport = 278,               /* syUImport  */
    sySImport = 279,               /* sySImport  */
    syIImport = 280,               /* syIImport  */
    syDImport = 281,               /* syDImport  */
    syIn = 282,                    /* syIn  */
    syOut = 283,                   /* syOut  */
    syInOut = 284,                 /* syInOut  */
    syUserImpl = 285,              /* syUserImpl  */
    syServerImpl = 286,            /* syServerImpl  */
    syRequestPort = 287,           /* syRequestPort  */
    syReplyPort = 288,             /* syReplyPort  */
    sySReplyPort = 289,            /* sySReplyPort  */
    syUReplyPort = 290,            /* syUReplyPort  */
    syType = 291,                  /* syType  */
    syArray = 292,                 /* syArray  */
    syStruct = 293,                /* syStruct  */
    syOf = 294,                    /* syOf  */
    syInTran = 295,                /* syInTran  */
    syOutTran = 296,               /* syOutTran  */
    syDestructor = 297,            /* syDestructor  */
    syCType = 298,                 /* syCType  */
    syCUserType = 299,             /* syCUserType  */
    syUserTypeLimit = 300,         /* syUserTypeLimit  */
    syOnStackLimit = 301,          /* syOnStackLimit  */
    syCServerType = 302,           /* syCServerType  */
    syPointerTo = 303,             /* syPointerTo  */
    syPointerToIfNot = 304,        /* syPointerToIfNot  */
    syValueOf = 305,               /* syValueOf  */
    syCString = 306,               /* syCString  */
    sySecToken = 307,              /* sySecToken  */
    syUserSecToken = 308,          /* syUserSecToken  */
    syServerSecToken = 309,        /* syServerSecToken  */
    syAuditToken = 310,            /* syAuditToken  */
    syUserAuditToken = 311,        /* syUserAuditToken  */
    syServerAuditToken = 312,      /* syServerAuditToken  */
    syServerContextToken = 313,    /* syServerContextToken  */
    syColon = 314,                 /* syColon  */
    sySemi = 315,                  /* sySemi  */
    syComma = 316,                 /* syComma  */
    syPlus = 317,                  /* syPlus  */
    syMinus = 318,                 /* syMinus  */
    syStar = 319,                  /* syStar  */
    syDiv = 320,                   /* syDiv  */
    syLParen = 321,                /* syLParen  */
    syRParen = 322,                /* syRParen  */
    syEqual = 323,                 /* syEqual  */
    syCaret = 324,                 /* syCaret  */
    syTilde = 325,                 /* syTilde  */
    syLAngle = 326,                /* syLAngle  */
    syRAngle = 327,                /* syRAngle  */
    syLBrack = 328,                /* syLBrack  */
    syRBrack = 329,                /* syRBrack  */
    syBar = 330,                   /* syBar  */
    syError = 331,                 /* syError  */
    syNumber = 332,                /* syNumber  */
    sySymbolicType = 333,          /* sySymbolicType  */
    syIdentifier = 334,            /* syIdentifier  */
    syString = 335,                /* syString  */
    syQString = 336,               /* syQString  */
    syFileName = 337,              /* syFileName  */
    syIPCFlag = 338                /* syIPCFlag  */
  };
  typedef enum yytokentype yytoken_kind_t;
#endif
/* Token kinds.  */
#define YYEMPTY -2
#define YYEOF 0
#define YYerror 256
#define YYUNDEF 257
#define sySkip 258
#define syRoutine 259
#define sySimpleRoutine 260
#define sySubsystem 261
#define syKernelUser 262
#define syKernelServer 263
#define syMsgOption 264
#define syUseSpecialReplyPort 265
#define syConsumeOnSendError 266
#define syMsgSeqno 267
#define syWaitTime 268
#define sySendTime 269
#define syNoWaitTime 270
#define syNoSendTime 271
#define syErrorProc 272
#define syServerPrefix 273
#define syUserPrefix 274
#define syServerDemux 275
#define syRCSId 276
#define syImport 277
#define syUImport 278
#define sySImport 279
#define syIImport 280
#define syDImport 281
#define syIn 282
#define syOut 283
#define syInOut 284
#define syUserImpl 285
#define syServerImpl 286
#define syRequestPort 287
#define syReplyPort 288
#define sySReplyPort 289
#define syUReplyPort 290
#define syType 291
#define syArray 292
#define syStruct 293
#define syOf 294
#define syInTran 295
#define syOutTran 296
#define syDestructor 297
#define syCType 298
#define syCUserType 299
#define syUserTypeLimit 300
#define syOnStackLimit 301
#define syCServerType 302
#define syPointerTo 303
#define syPointerToIfNot 304
#define syValueOf 305
#define syCString 306
#define sySecToken 307
#define syUserSecToken 308
#define syServerSecToken 309
#define syAuditToken 310
#define syUserAuditToken 311
#define syServerAuditToken 312
#define syServerContextToken 313
#define syColon 314
#define sySemi 315
#define syComma 316
#define syPlus 317
#define syMinus 318
#define syStar 319
#define syDiv 320
#define syLParen 321
#define syRParen 322
#define syEqual 323
#define syCaret 324
#define syTilde 325
#define syLAngle 326
#define syRAngle 327
#define syLBrack 328
#define syRBrack 329
#define syBar 330
#define syError 331
#define syNumber 332
#define sySymbolicType 333
#define syIdentifier 334
#define syString 335
#define syQString 336
#define syFileName 337
#define syIPCFlag 338

/* Value type.  */
#if ! defined YYSTYPE && ! defined YYSTYPE_IS_DECLARED
union YYSTYPE
{
#line 176 "parser.y"

    u_int number;
    identifier_t identifier;
    string_t string;
    statement_kind_t statement_kind;
    ipc_type_t *type;
    struct
    {
      u_int innumber;		/* msgt_name value, when sending */
      string_t instr;
      u_int outnumber;	/* msgt_name value, when receiving */
      string_t outstr;
      u_int size;		/* 0 means there is no default size */
    } symtype;
    routine_t *routine;
    arg_kind_t direction;
    argument_t *argument;
    ipc_flags_t flag;

#line 253 "parser.h"

};
typedef union YYSTYPE YYSTYPE;
# define YYSTYPE_IS_TRIVIAL 1
# define YYSTYPE_IS_DECLARED 1
#endif


extern YYSTYPE yylval;


int yyparse (void);


#endif /* !YY_YY_PARSER_H_INCLUDED  */
